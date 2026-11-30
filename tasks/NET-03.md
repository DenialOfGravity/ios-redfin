# NET-03: Wi-Fi: interrupt-driven CE path and WMI power save

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/NET-03` (worktree `~/wt/NET-03`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 3-4 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | NET-02, PWR-01 |
| Kernel changes | commits on `task/NET-03` in `xnu/src` (no patch numbers any more); old reserved range 1570-1579 |

## Read
- claude/redfin-status-2026-11-25-wakeups.md (1309, Next 5)
- claude-docs/redfin-wrapup-2026-11-25-xnu-bridges.md (Open 1) on disk

## Where it stands (2026-11-26; verify on the phone before relying on it)
sweet_wlan polls the copy engines (no CE interrupts): 1309 cut wakes from ~430/s to 21-64/s at a latency cost (+8 ms on, +25 ms off). Background scans still poll at 2 ms. WMI power save (PS_ON, beacon listen interval) untuned.

## Goal
CE interrupts drive rx/tx completion (polling only as a fallback), WMI power save on when idle; idle wakeups and ping latency both better than 1309's trade-off.

## Steps
1. Find the WCN3990 CE IRQ lines on SM7250 (stock devicetree: wlan node interrupts) and how Linux ath10k_snoc enables them.
2. Wire them through our interrupt controller code behind kern.sweet_wlan_irq; keep polling as fallback.
3. WMI_STA_POWERSAVE_MODE/PARAM like ath10k; DTIM-based listen interval.
4. Measure: kernel_task wakeups (display off/on), ping RTT, throughput (SSH transfer as in the wake doc).

## Done when
Wakeups ≤ 1309 numbers and ping within ~2 ms of no-polling baseline; throughput unchanged.

## Result log
