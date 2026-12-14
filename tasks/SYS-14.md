# SYS-14: Fix third-party SafariViewService OAuth rejection (Gmail/YouTube) and QUIC/IPv6 30s stalls

| | |
|---|---|
| State | done |
| Owner | SYS-14/antigravity |
| Branch | `task/SYS-14` (worktree `~/wt/SYS-14`) |
| Priority | tier 2 of 4 (P1) |
| Value / complexity | 4/5 / 2/5 |
| Phone use | light (deploy & test Gmail/YouTube sign-in + App Store / Safari loading) |
| Owner needed | yes (sign-in prompt verification in Gmail/YouTube if interactive) |
| Depends on | nothing |
| Related | NET-08, SYS-13 |
| Learnings | wifi, tooling |
| Visual check | no |
| Kernel changes | TBD (likely userspace/SpringBoard/FrontBoard entitlements or network/sysctl/QUIC config) |

## Problem

Two user-facing networking and authentication failures were confirmed in the 2026-12-14 triage logs (`logs/triage-20261214/`):

1. **Google account login broken in both Gmail and YouTube (`SFSafariViewController` OAuth rejected)**:
   - Both apps invoke `SFSafariViewController` (`com.apple.SafariViewService`) for Google OAuth sign-in.
   - `FBSystemService` rejects the launch with:
     `FBSOpenApplicationErrorDomain code 3 (Security): "Un-trusted clients may not open applications in the background."`
   - `SafariServices` logs `Failed to get remote view controller` and `Failed to present SafariViewService`, so Google sign-in never opens.
   - Likely caused by missing/broken code-signing trust, FrontBoard/RunningBoard entitlement checks, or AMFI/trustcache handling for third-party apps opening `com.apple.SafariViewService` / `ASWebAuthenticationSession`.

2. **QUIC / IPv6 30.5-second stalls slowing App Store images and online content**:
   - `AppStore[651]` connections over QUIC/IPv6 to `is1-ssl.mzstatic.com:443` and `amp-api-edge.apps.apple.com:443` stall for `30.5 s` before failing with `nw_read_request_report: Operation timed out` and falling back.
   - In contrast, TCP/HTTP2 connections (e.g., Apple Maps, `play.googleapis.com`) complete in 116-231 ms, explaining why Apple Maps is snappy while App Store images and some web assets load very slowly.
   - Investigate whether IPv6 UDP/QUIC packets are being dropped/blackholed (kernel `sweet_wlan.c` / IPv6 checksum / UDP GSO / MTU / firewall / router IPv6 RA) or if QUIC/IPv6 path selection is misconfigured.

## Goal

1. Third-party apps (Gmail, YouTube, etc.) can launch `com.apple.SafariViewService` / `ASWebAuthenticationSession` without `FBSOpenApplicationErrorDomain code 3` security rejections, unblocking Google account sign-in.
2. App Store (`is1-ssl.mzstatic.com`, `amp-api-edge.apps.apple.com`) and Safari no longer hit 30.5 s QUIC/IPv6 timeouts; online content and App Store images load promptly.

## Steps

1. Reproduce and trace the `FBSystemService` `FBSOpenApplicationErrorDomain code 3` rejection in `oslog` (FrontBoard, runningboardd, SpringBoard, SafariViewService, AMFI/entitlements/TCC/bypass tweaks).
2. Identify the exact entitlement/trust check failing for third-party `SafariViewService` requests and implement the minimal fix.
3. Capture/trace a QUIC/IPv6 request to `is1-ssl.mzstatic.com:443` (check IPv6 routing, `ifconfig`, `ndp -a`, `netstat`, `sweet_wlan` UDP/IPv6 TX/RX checksums & fragmentation) to find why UDP/QUIC stalls for 30.5 s while TCP succeeds in ~150 ms.
4. Fix the QUIC/IPv6 root cause, verify App Store image load latency and Gmail/YouTube sign-in sheet presentation, smoke test, and merge.

## Done when

- Tapping Sign In in Gmail and YouTube cleanly opens `SafariViewService` (no `FBSOpenApplicationErrorDomain code 3` errors).
- App Store images (`is1-ssl.mzstatic.com`) load without 30.5 s QUIC/IPv6 timeouts.
- Smoke test passes and `task/SYS-14` is merged into `main`.

## Stop and report if

- Fixing `SafariViewService` trust requires modifying Apple system binaries rather than an existing hook/configuration/entitlement path.

## Result log
- 2026-12-14 11:46 SYS-14/antigravity [rtr-0071 (F5BFA842)]: started (antigravity): read learnings wifi, tooling, apps, launchd; diagnosing SafariViewService OAuth rejection (FBSOpenApplicationErrorDomain code 3) and QUIC/IPv6 30.5 s stalls
- 2026-12-14 12:18 local [rtr-0071 (F5BFA842)]: FIXED & VERIFIED (phone-state + PWR-14): (1) OAuth / SafariViewService: 172 Apple /Applications/*.app/Info.plist files had CADisableMinimumFrameDurationOnPhone added on 2026-11-04 (superseded by SweetFPS.dylib), breaking CodeDirectory slot -1 (-67030 / libmis 0xe8008001) so LaunchServices registered all /Applications/*.app with 0 entitlements (SVS hasViewServicesEntitlement=0 -> FBSOpenApplicationErrorDomain code 3 Security). Restored all 172 unmodified Apple Info.plists from backup-highrate/infoplist-pre-highrate-20261104.tar (exact SHA-256 match to CD slot -1), ran LSREG_UID=501 lsreg -r (System/Internal apps with ents 16/192 -> 177/192; SVS 0 -> 104 ents, hasViewServicesEntitlement=1; driverkitd 0.41s, no loop) and resprung SpringBoard. Verified Gmail and YouTube Sign In both launch SafariViewService + AuthenticationServicesUI and load accounts.google.com cleanly with 0 FBSOpenApplicationErrorDomain errors. (2) QUIC/IPv6 30.5s stalls: already resolved by PWR-14 (SW_RX_RING 32->256) — verified on rtr-0071 with App Store IPv6 QUIC 48-88 ms (is1-ssl.mzstatic.com 87.8 ms), Safari example.com instant, WLAN rx 218056 msdus 218062 qdrop 0 rxdrop 0. No kernel or repo code changes needed.
