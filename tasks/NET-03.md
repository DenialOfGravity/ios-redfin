# NET-03: Wi-Fi: interrupt-driven CE path and WMI power save

| | |
|---|---|
| State | done |
| Owner | NET-03/pi |
| Branch | `task/NET-03` (worktree `~/wt/NET-03`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 3-4 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | NET-02, PWR-01 |
| Kernel changes | commits on `task/NET-03` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-25-wakeups.md (1309, Next 5)
- claude-docs/redfin-wrapup-2026-11-25-xnu-bridges.md (Open 1) on disk

## Where it stands (2026-11-26; verify on the phone before relying on it)
sweet_wlan polls the copy engines (no CE interrupts): 1309 cut wakes from ~430/s to 21-64/s at a latency cost (+8 ms on, +25 ms off). Background scans still poll at 2 ms. WMI power save (PS_ON, beacon listen interval) untuned.

## Goal
CE interrupts drive rx/tx completion (polling only as a fallback), WMI power save on when idle; idle wakeups and ping latency both better than 1309's trade-off.

## Steps
1. Find the WCN3990 CE IRQ lines on SM7250 (stock devicetree: wlan node interrupts) and how Linux ath10k_snoc enables them.
2. Wire them through our interrupt controller code behind kern.sweet_wlan_irq (keep polling as fallback); default it on once verified.
3. WMI_STA_POWERSAVE_MODE/PARAM like ath10k; DTIM-based listen interval.
4. Measure: kernel_task wakeups (display off/on), ping RTT, throughput (SSH transfer as in the wake doc).

## Done when
Wakeups ≤ 1309 numbers and ping within ~2 ms of no-polling baseline; throughput unchanged.

## Result log
- 2026-12-10 02:55 NET-03/pi [rtr-0028 (06AA2F98)]: starting: auditing SM7250 WCN3990 CE IRQ lines, XNU GICv3 SPI registration, and sweet_wlan.c CE/WMI PS paths
- 2026-12-10 03:04 NET-03/pi [rtr-0030 (100FD15B)]: implemented & built task/NET-03 (878a55e5, 19s, ISA check ok): SM7250 WCN3990 CE0..11 GIC SPI IRQs (kern.sweet_wlan_irq, default 1, polling fallback 0) + lockless ISR-safe wake + ath10k WMI STA_PS_PARAM + DTIM listen interval (kern.sweet_wlan_ps=1, ps_listen=3). Next: RAM-boot, A/B ping RTT / wakeups / SSH throughput.
- 2026-12-10 03:49 NET-03/pi [rtr-0033 (27EC6FB0)]: merged: task/NET-03 (878a55e5, 43acf7b4) into main. Changes: wired SM7250 WCN3990 RX CE GIC SPIs (113/447/118/114/151/152/119 from live.dtb, mask 0xf26) through sweet_spi_attach with level-masked ISR + lockless atomic thread_wakeup (kern.sweet_wlan_irq=1 default, 0=polling fallback), 64-desc burst drain in ce_poll, and ath10k-tuned WMI STA_PS_PARAM + VDEV_PARAM_LISTEN_INTERVAL (kern.sweet_wlan_ps=1 default, kern.sweet_wlan_ps_listen=3); updated devices/redfin/device.conf + docs/devices/redfin.md. Verified on rtr-0033 (kern.uuid 27EC6FB0): booted verified, 618.0 s (>10 min) clean smoke (0 panics, 0 new crashes, temp 41.1 C, cpu 2.2%, cellular link state 2, display/touch OK, tx 23488/23488 fail 0, rx 15203 rxdrop 0, rec 0 wd 0/0/0). Live A/B over Wi-Fi (192.168.0.238): (1) Display ON ping RTT 24.6 ms (1309 polling) / 11.9 ms (up_ms=1) -> 7.3 ms avg (2.1 ms min) with irq=1; (2) SSH 10 MB throughput 3.13 MB/s (25.0 Mbps) -> 4.27 MB/s (34.2 Mbps, +36%); (3) Display ON idle wakes 68.7/s -> 14.5/s (tmo 0.0/s); (4) Display OFF ping (ps=0) 38.3 ms -> 4.9 ms (mdev 0.5 ms); (5) Display OFF idle wakes 26.3/s -> 2.3/s (79 wakes / 35 s with irq=1 ps=1 listen=3; DTIM buffering verified 3.7-373 ms 0% loss). Left on phone: none.
