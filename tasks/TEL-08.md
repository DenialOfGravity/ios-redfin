# TEL-08: Personal Hotspot

| | |
|---|---|
| State | doing |
| Owner | TEL-08/antigravity |
| Branch | `task/TEL-08` (worktree `~/wt/TEL-08`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 4-6 agent-days |
| Phone use | heavy |
| Owner needed | Owner connects a second device to the hotspot. |
| Depends on | NET-02 (helps) |
| Overlaps (coordinate) | TEL-07, NET-03 |
| Kernel changes | commits on `task/TEL-08` in `xnu/src` |

## Read
- claude/redfin-status-2026-11-17-celldata-WORKING.md
- ctx patches 1308 (kernel Wi-Fi driver)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Never tried. Needs: CommCenter's tethering APN/context, the WCN3990 in AP mode (WMI vdev type AP, beaconing, WPA2 4-way in the firmware or hostapd-style in wifid/iOS's MobileWiFi), iOS's NAT (pf/bridge in the kernel), and USB tethering as an easier first step.

## Goal
Hotspot over Wi-Fi (and/or USB) gives a second device internet through cellular.

## Steps
1. Research what iOS's Personal Hotspot asks of the Wi-Fi driver (apple80211 ioctls for AP mode on the iPhone X Broadcom path) vs what sweet_wlan/redwood_apple80211 answers.
2. If AP mode is big, do USB first only if it's cheap (our USB is the ue0 debug link: don't break pa's link; likely skip).
3. Implement AP mode in sweet_wlan behind a sysctl; test with the owner's device; tiny transfers.

## Done when
Second device browses through the hotspot.

## Stop and report if
If the Settings pane is hidden by carrier config: report, don't patch.

## Result log
- 2026-12-14 18:52 TEL-08/antigravity [rbt07 (4BA9445C)]: started
- 2026-12-14 19:16 TEL-08/antigravity [rbt07 (4BA9445C)]: Read learnings: wifi L1, cellular L1-L5, usb L3-L4, boot L1-L4, oslog L1. Verified Settings shows Personal Hotspot (not hidden), misd authenticates carrier tethering (max_hosts=5), /dev/pf + if_bridge + bootpd + hostapd all present. Decoded iOS 16.7.16 wifid/IO80211/hostapd SoftAP ABI (CAP_HOSTAP bit 7, VIRTUAL_IF_CREATE role=7 -> ap1, IO80211VirtualInterfaceRole=SoftAP, HOST_AP_MODE 0x5dc, hostapd CIPHER_KEY/STA_IE_LIST/STA_AUTHORIZE/STA_DEAUTH/STA_ARRIVE/STA_LEAVE). Committed dcd4d9a6 on task/TEL-08 implementing WCN3990 vdev 1 AP engine + ap1 + Apple80211 SoftAP ioctls behind kern.sweet_wlan_ap; XNU build in progress.
