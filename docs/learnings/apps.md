# Learnings: apps

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn apps --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-03 18:28 · STR-09/claude · rstr03j (309DC146) · observed
A new app copied into /Applications: 'lsreg APP' returns 0 (LaunchServices OSStatus -9499 at _LSRegisterBundleNode, only visible in 'pa oslog lsreg ... --debug'); 'lsreg -r' registers it as a System app and persists. Apps run as mobile: write app data under /var/mobile/Library, not /var/local/scratch (root-only).
Evidence: STR-09 2026-12-03 rstr03j: SweetStore.app lsreg -> 0 + -9499; lsreg -r -> listed System; scratch write failed EPERM, /var/mobile/Library/SweetStore ok

### L2 · 2026-12-14 12:18 · local · rtr-0071 (F5BFA842) · observed
Modifying a signed Apple /Applications/*.app/Info.plist without re-signing breaks CodeDirectory slot -1 (Security -67030 / libmis 0xe8008001), so MobileInstallation silently registers the app in LaunchServices with 0 entitlements. For SafariViewService.app, missing com.apple.UIKit.vends-view-services causes FrontBoard to block all third-party ASWebAuthenticationSession/SFSafariViewController OAuth (Gmail, YouTube) with FBSOpenApplicationErrorDomain code 3 Security. Restoring unmodified Info.plist + LSREG_UID=501 lsreg -r + SpringBoard respring restores all 177/192 system app entitlements (SVS: 104 ents, hasViewServicesEntitlement=1).
Evidence: SYS-14 2026-12-14 rtr-0071: Nov 4 CADisableMinimumFrameDurationOnPhone edit broke 172 /Applications/*.app Info.plist SHA-256 vs CD slot -1; restored infoplist-pre-highrate-20261104.tar + lsreg -r -> SVS 0->104 ents, Gmail & YouTube OAuth loaded accounts.google.com cleanly

### L3 · 2026-12-14 13:07 · local · rtr-0071 (F5BFA842) · observed
MobileNotes Coherence crash (CRAssetManager.swift:368 SIGTRAP EACCES): on unsandboxed SWEET, Coherence walks up isWritableFileAtPath: past MobileNotes's container UUID and /private/var/mobile/Containers/Data/Application (0755 mobile:mobile) until /private/var/mobile/Containers/Data (0755 root:mobile), then fails mkdir /private/var/mobile/Containers/Data/tmp/com.apple.coherence. Fix: mkdir -p /private/var/mobile/Containers/Data/tmp && chmod 1777 /private/var/mobile/Containers/Data/tmp.
Evidence: GPU-41: Coherence disassembly 0x1b6db1850..0x1b6db1b20 + live MobileNotes verification
