# NET-08: WCN3990 Wi-Fi IRQ + STA PS beacon-miss, push latency & WoWLAN validation

| | |
|---|---|
| State | done |
| Owner | NET-08/pi |
| Branch | `task/NET-08` (worktree `~/wt/NET-08`) |
| Priority | Tier 3 |
| Value / complexity | 3/5 / 2/5 |
| Phone use | medium |
| Owner needed | no |
| Depends on | NET-03 (done) |
| Related | NET-03, PWR-09 |
| Kernel changes | commits on `task/NET-08` in `xnu/src` (`sweet_wlan.c`) if fixes needed |

## Problem

`NET-03` enabled interrupt-driven WCN3990 CE RX (`kern.sweet_wlan_irq=1`) and ath10k-tuned WMI STA power save (`kern.sweet_wlan_ps=1`, `listen=3`), cutting Display-OFF idle wakes from `26.3/s` to `2.3/s`. Before `PWR-09` (AP system sleep) builds on top of it, we should verify edge cases under sustained Display-OFF `ps=1`:
1. Beacon-miss / AP disassociation stability over multi-minute Display-OFF idle periods.
2. Inbound TCP/UDP wake latency (simulating APNs push / VoIP ring arriving while Display is OFF and `ps=1` is active).
3. Clean recovery after AP-side idle timeout / roam / rapid screen-off→screen-on transitions, plus documenting exact WCN3990 WoWLAN WMI capabilities for `PWR-09`.

## Goal

Measure and harden WCN3990 `irq=1` + `ps=1` across Display-OFF idle stability, inbound packet latency, burst recovery, and WMI WoWLAN capability audit. Fix any beacon-miss, wake-latency spike, or CE IRQ edge case found in `sweet_wlan.c`, and document WoWLAN readiness for `PWR-09`.

## Steps

1. Audit `sweet_wlan.c` WMI STA PS, beacon-miss handling (`WMI_ROAM_REASON_BMISS`), and WoWLAN WMI commands/service-bitmap bits reported by WCN3990 firmware.
2. Run Display-OFF soak + inbound latency / TCP keepalive / burst throughput / rapid display-toggle tests comparing `ps=1 listen=3` vs `ps=1 listen=1` vs `ps=0`.
3. Fix any edge cases in `sweet_wlan.c` (e.g. PS exit latency, listen interval tuning, beacon-miss recovery, or IRQ stats), verify with 10-min smoke, document findings in `docs/devices/redfin.md`, and merge to `main`.

## Done when

- Display-OFF `ps=1` inbound push/TCP latency, beacon-miss rate (0 unintended drops), and burst recovery measured and verified; any fixes merged to `main` with 10-min smoke; WCN3990 WoWLAN readiness documented for `PWR-09`.

## Stop and report if

- Wi-Fi drops association during Display-OFF idle and requires an AP-side setting change.

## Result log
- 2026-12-10 09:59 NET-08/pi [rtr-0047 (D63E98B6)]: starting: auditing WCN3990 WMI WoWLAN service bitmap and adding bmiss/WoW telemetry to sweet_wlan.c; Display-OFF ps=1 latency soak already measured (0 bmiss, listen=3 avg 162.9ms/max 280.0ms, TCP 6.2ms, burst 4.26 MB/s)
- 2026-12-10 10:12 NET-08/pi [rtr-0048 (341FEF44)]: merged: task/NET-08 (9fd58108, bcd17213) into main. Exposed WCN3990 WMI WoWLAN service bits (WOW=1, GTK_OFFLOAD=1, ARPNS_OFFLOAD=0, EXT_WOW=1) and bmiss/kickout counters in kern.sweet_wlan_stats (sweet_wlan.c) and updated docs/devices/redfin.md for PWR-09 readiness. Validated Display-OFF ps=1 across rtr-0047 & rtr-0048 (kern.uuid 341FEF44): 5-min continuous ps=1 soak + 4x rapid OFF<->ON cycles + 623.5 s clean smoke (0 panics, 0 stalls, 0 new crashes, temp 43.1 C, tx 8267/8267 fail 0, qdrop 0, rxdrop 0, bmiss 0/0, ps 1/1/9/3, wow 1/1/0/1); cold inbound wake from PS sleep listen=3 avg 162.9 ms / max 280.0 ms (follow-up TCP SYN-ACK avg 6.2 ms), listen=1 avg 147.2 ms / max 224.0 ms (TCP 7.1 ms), post-wake 10 MB Wi-Fi burst 4.26 MB/s, HTTPS 200, cellular link state 2, display/touch OK. Left on phone: none.
