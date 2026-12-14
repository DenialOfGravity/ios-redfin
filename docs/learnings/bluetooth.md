# Learnings: bluetooth

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn bluetooth --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-14 16:04 · NET-06/gemini · rbt01 (0F80C3FC) · observed
Skywalk com.apple.uart.sk.bluetooth uses NEXUS_TYPE_KERNEL_PIPE with NEXUS_ATTR_ANONYMOUS=1 (non-UPP mode: detach+free TX packets in sync_tx so kr_txfinalize refills cleanly, alloc+attach RX packets in sync_rx, never destroy nexus in ctl_disconnect because bluetoothd may close the control socket while the channel stays open; round 63 requested slots to 64 for Skywalk's 1 sentinel slot).
Evidence: NET-06 rtr-0072 + rbt01: bluetoothd without BT_HCI_TRANSPORT connects natively on com.apple.uart.sk.bluetooth (ctl=3 ch=3 open=1 buf=1024 slots=64/64 tx=11398B/525S rx=31389B/550S err=0 across restarts and WCN3998 recoveries).
