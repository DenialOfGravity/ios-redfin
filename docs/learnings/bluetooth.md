# Learnings: bluetooth

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn bluetooth --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-14 16:04 · NET-06/gemini · rbt01 (0F80C3FC) · observed
Skywalk com.apple.uart.sk.bluetooth uses NEXUS_TYPE_KERNEL_PIPE with NEXUS_ATTR_ANONYMOUS=1 (non-UPP mode: detach+free TX packets in sync_tx so kr_txfinalize refills cleanly, alloc+attach RX packets in sync_rx, never destroy nexus in ctl_disconnect because bluetoothd may close the control socket while the channel stays open; round 63 requested slots to 64 for Skywalk's 1 sentinel slot).
Evidence: NET-06 rtr-0072 + rbt01: bluetoothd without BT_HCI_TRANSPORT connects natively on com.apple.uart.sk.bluetooth (ctl=3 ch=3 open=1 buf=1024 slots=64/64 tx=11398B/525S rx=31389B/550S err=0 across restarts and WCN3998 recoveries).

### L2 · 2026-12-14 17:06 · local · rbt04 (91F49AC5) · observed
WCN3998 BT 5.0 Extended LE lockout + 0xFD48 RPA + 0x0edc diag ACL: WCN3998 advertises Extended/Periodic LE Advertising in 0x1002/0x2003, causing iOS 16 bluetoothd to send 0x204a (LE_Read_Periodic_Advertiser_List_Size) at init; per BT 5.0 s3.1.1 that locks WCN3998 out of all Legacy LE commands (0x2006..0x200c) with 0x0C until HCI_Reset, and bluetoothd also sends its LE Random Address via Broadcom VSC 0xFD48 sub=0x01 rather than 0x2005 (causing WCN3998 to reject 0x200c with 0x12). Fix in sweet_bt.c: mask 0x2035..0x204a in 0x1002 octets 36-39 + 0x2003 bits 12-13, intercept 0x2035..0x204a locally, synchronously forward 0xFD48 sub=0x01 RPA via 0x2005 (with static-random fallback before 0x2006/0x200b/0x200d), and drop QCA internal 0x0edc diagnostic ACL packets.
Evidence: rbt02 trace showed 0x204a -> 0x2007/0x200b/0x200c all 0x0C + 0x0edc ACL spam; rbt03 fixed 0x0C and exposed 0x200c 0x12 (0x2005 never sent); rbt04 achieved 209 Advertising Events / 30+ unique CBDevices in 8 s, 0 ACL errors, Classic Inquiry 0x0401 ok, 46 ads/4s after bluetoothd restart, 16 ads/4s after WCN3998 recovery.
