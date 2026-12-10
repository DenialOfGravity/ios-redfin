# NET-05: AirDrop / AWDL research

| | |
|---|---|
| State | todo |
| Owner | NET-05/pi |
| Branch | `task/NET-05` (worktree `~/wt/NET-05`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 2/5 / 5/5 |
| Estimate | 2 (research) agent-days |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | SYS-03 (wifip2pd loop) |
| Kernel changes | commits on `task/NET-05` in `xnu/src` |

## Read
- claude/redfin-inventory-2026-11-16.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Never tried. AirDrop needs AWDL (Apple Wireless Direct Link) in the Wi-Fi driver: a second virtual interface (awdl0) with Apple's own channel-sequencing and action frames, normally done by Broadcom firmware. The WCN3990 has no AWDL; OWL (open source, userland AWDL on monitor mode + injection) is the only precedent. wifip2pd loops every 10 s (likely because awdl0 is absent).

## Goal
Feasibility report: can the WCN3990 do monitor + injection + fast channel switching enough for an OWL-like AWDL in the kernel; what wifip2pd expects from the driver; size estimate.

## Steps
1. Read OWL's design (public paper/code) and what apple80211 ioctls wifip2pd uses (from the dyld cache on the PC).
2. Check WCN3990 firmware features (monitor mode, raw tx) from public ath10k docs.

## Done when
Report.

## Out of scope
Implementation.

## Result log
- 2026-12-10 02:13 NET-05/pi [rtr-0025 (6606E940)]: starting desk research: AWDL/AirDrop feasibility on WCN3990 and wifip2pd apple80211 expectations

### Report: AirDrop / AWDL Feasibility on Pixel 5 WCN3990 (2026-12-10)

#### 1. What iOS 16.7 (`wifip2pd`, `sharingd`, `IO80211`) Expects from the Driver

- **Daemon status update (`SYS-03`):** Contrary to the 2026-11-16 note, `wifip2pd` no longer crash-loops on current builds (`0` spawns and `0` `CRASH` lines over a 3 h steady-state window in `SYS-03`). No stub `awdl0` is needed to silence daemon churn.
- **Interface & ioctl surface (verified in iOS 16.7 DSC `IO80211`/`WiFiPeerToPeer` and `kernelcache`):**
  - `en0` must implement `APPLE80211_IOC_VIRTUAL_IF_CREATE` / `DELETE` to instantiate a secondary virtual interface **`awdl0`** (`IO80211VirtualInterface` + `IO80211AWDLPeerManager`) carrying an `fe80::` link-local IPv6 address for mDNS (`_airdrop._tcp` on `ff02::fb%awdl0`) and peer-to-peer HTTPS/TLS transfers.
  - The iOS 16.7 kernel defines **80 `APPLE80211_IOC_AWDL_*` ioctls** (our `redwood_apple80211.c` currently implements ~20 basic STA ioctls and zero virtual-interface/AWDL ioctls). Even a minimal AirDrop-capable subset requires ~25–30 ioctls: `AWDL_SYNC_ENABLED`, `AWDL_SYNC_PARAMS`, `AWDL_SYNC_STATE`, `AWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE`, `AWDL_ELECTION_PARAMS`, `AWDL_TOP_MASTER`, `AWDL_BSSID`, `AWDL_OPER_MODE`, `AWDL_STRATEGY`, `AWDL_SOCIAL_TIME_SLOTS`, `AWDL_PEER_TRAFFIC_REGISTRATION`, `AWDL_PEERS_INFO`, `AWDL_BTLE_PEER_INDICATION`, `AWDL_BTLE_ENABLE_SYNC_WITH_PARAMS`, and `AWDL_ENCRYPTION_KEYS` / `AWDL_AES_KEY`.
  - **End-to-end AirDrop flow:** `sharingd` / `wirelessproxd` first advertises & detects nearby Apple devices over **BLE Continuity**, then triggers `awdl0` via `APPLE80211_IOC_AWDL_BTLE_PEER_INDICATION`, runs AWDL synchronization/election, resolves `_airdrop._tcp` over IPv6 multicast on `awdl0`, and transfers files over TLS/HTTP.

#### 2. OWL Architecture vs Qualcomm WCN3990 (`ath10k_snoc` / `wlanmdsp.mbn`) Capabilities

- **What OWL (`seemoo-lab/owl`) requires:**
  - Open-source AWDL (OWL) emulates Broadcom's in-firmware AWDL engine in host software using:
    1. **Active monitor mode** receiving raw 802.11 management/action frames (OUI `00:17:f2`, Action type `0x08` PSF/MIF) and AWDL data frames (`BSSID 00:25:00:ff:94:73`, LLC/SNAP `00:17:f2:08:00`).
    2. **Raw 802.11 data & action frame injection** with arbitrary BSSID and radiotap TX rates.
    3. **Hard real-time 16 TU (`16.384 ms`) channel hopping** across a 16-slot channel sequence (social channels 6, 44, 149 + negotiated data channels) with `< 1–2 ms` guard time and sub-millisecond TSF synchronization to the elected Master.
    - Even on Linux, OWL only works reliably on soft-MAC cards (`ath9k` or patched `nexmon` Broadcom) and requires taking the interface off infrastructure STA mode (no STA+AWDL concurrency on single-radio soft-MAC).
- **WCN3990 (`ath10k_snoc`, WMI-TLV `wlanmdsp.mbn`) hard limitations:**
  1. **No in-firmware AWDL:** `wlanmdsp.mbn` is Qualcomm-signed closed firmware supporting STA, SAP, P2P-GO/Client, and passive MONITOR vdevs — no AWDL election, PSF/MIF beacon engine, or 16 TU slot scheduler.
  2. **Channel-switching latency is ~10–30 ms (too slow for 16.384 ms AWs):** Host-driven channel switching via `WMI_VDEV_STOP`/`WMI_VDEV_START` or off-channel scan over CE/WMI cannot hit AWDL's 16 TU slot cadence or `< 2 ms` guard time, and tears down or stalls the concurrent `en0` STA link (WCN3990 MCC only schedules standard 100 TU Wi-Fi P2P/STA intervals, not arbitrary 16-slot AWDL sequences).
  3. **Raw 802.11 data-frame injection unavailable in production SNOC firmware:** While `sweet_wlan.c` already supports management/action TX via `WMI_MGMT_TX_SEND_CMDID` (`0x7008`), WCN3990 SNOC production firmware disables `HTT` raw-mode data TX (`ATH10K_HW_PARAM_RAWMODE`), preventing peerless AWDL data frames (`BSSID 00:25:00:ff:94:73`) from being injected cleanly alongside an active STA vdev.

#### 3. Verdict & Size Estimate

- **Recommendation: NO-GO / Not Feasible for real AirDrop on WCN3990.**
  - Full concurrent Wi-Fi + AWDL is impossible without modifying Qualcomm-signed `wlanmdsp.mbn` firmware.
  - Even a severely degraded, single-channel (e.g., pinned ch 6 or ch 149, Wi-Fi disconnected) OWL-in-kernel experiment would take **15–25+ agent-days** (building `awdl0`, OWL election/PSF/MIF/data state machine, ~30 `APPLE80211_IOC_AWDL_*` ioctls, BLE trigger plumbing, and fighting `wlanmdsp.mbn` raw-TX restrictions), while still failing whenever a peer iPhone/Mac hops off the pinned channel or requires AWDL encryption.
- 2026-12-10 02:15 NET-05/pi [rtr-0025 (6606E940)]: Research report complete (closing as done; implementation out of scope / NO-GO): iOS 16.7 defines 80 APPLE80211_IOC_AWDL_* ioctls and requires 16 TU (16.384 ms) channel hopping + peerless raw 802.11 data injection on awdl0. WCN3990 SNOC firmware (wlanmdsp.mbn) has no AWDL engine, ~10-30 ms WMI channel switching (too slow + breaks concurrent STA), and disables HTT raw data TX. Even a single-channel Wi-Fi-off OWL prototype would cost 15-25+ agent-days with poor interoperability. wifip2pd already stopped looping (SYS-03).
- 2026-12-10 09:42 owner-sync/pi [rtr-0046 (32F582F7)]: Reopened to blocked pending owner decision after deeper AirDrop/AWDL vs Wi-Fi Aware / Pixel hardware explanation.
- 2026-12-10 09:50 owner-sync/pi [rtr-0047 (D63E98B6)]: Owner approval (2026-12-10): GO for 0.5-day empirical WCN3990 (wlanmdsp.mbn) hardware probe before final Go/No-Go — test (1) WMI_VDEV_TYPE_MONITOR + HTT raw-mode 802.11 data TX support, (2) actual channel-switch / off-channel dwell latency, and (3) receiving AWDL PSF frames on ch 6/44/149. Ready for implementation.
- 2026-12-10 12:22 NET-05/pi [rtr-0054 (C2B34BBA)]: Empirical WCN3990 hardware probe complete on task/NET-05 (8c2cffee, probed on rtr-0053/rtr-0054, temporary probe reverted from sweet_wlan.c): DEFINITIVE NO-GO for AWDL/AirDrop — (1) HTT raw-mode 802.11 data TX fatally crashes wlanmdsp.mbn (immediate WMI deadlock + WLFW timeout); (2) channel switching takes 7.5-12.8 ms (VDEV_RESTART), 18.1-20.6 ms (STOP+START), or 12.5-29.2 ms (WMI_START_SCAN) vs AWDL 16.384 ms AW / <2 ms guard; (3) concurrent monitor vdev delivers 0 raw HTT data frames and 0 frames on ch 149 (passive scan mgmt RX works on ch 6/44/149, 0 nearby AWDL emitters seen). Full report in tasks/NET-05.md on task/NET-05.
