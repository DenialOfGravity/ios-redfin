# Learnings: apps

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn apps --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-03 18:28 · STR-09/claude · rstr03j (309DC146) · observed
A new app copied into /Applications: 'lsreg APP' returns 0 (LaunchServices OSStatus -9499 at _LSRegisterBundleNode, only visible in 'pa oslog lsreg ... --debug'); 'lsreg -r' registers it as a System app and persists. Apps run as mobile: write app data under /var/mobile/Library, not /var/local/scratch (root-only).
Evidence: STR-09 2026-12-03 rstr03j: SweetStore.app lsreg -> 0 + -9499; lsreg -r -> listed System; scratch write failed EPERM, /var/mobile/Library/SweetStore ok
