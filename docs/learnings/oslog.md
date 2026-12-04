# Learnings: oslog

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn oslog --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 10:45 · STR-07/claude · rstr07b (046A6151) · observed
pa oslog <proc> and /var/local/bin/oslogshow do NOT surface os_log output from injected dylibs, execve wrappers, or short-lived helpers (installd_wrap, mishook, appleid-construct) even when they definitely run - absence of a log line is NOT evidence a hook failed to load. Confirm hooks by their EFFECTS instead (sctl kern.sweet_* state, Accounts DB/ .out file writes, the install error changing). The sweet_* kernel state is read with /var/local/bin/sctl (no on-phone 'sysctl'); process list is /var/local/bin/ps; there is no launchctl/basename/ldid on the phone (toybox shell), use full paths.
Evidence: STR-07 2026-12-04: appleid-construct demonstrably ran (fresh .out entries) yet oslogshow showed nothing for it or mishook/installd_wrap; sctl kern.sweet_fairplay_state used for STR-03
