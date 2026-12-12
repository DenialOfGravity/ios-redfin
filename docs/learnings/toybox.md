# Learnings: toybox

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn toybox --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 22:29 · HK-tools/claude · rtel06b (67268D98) · observed
The phone's toybox has no ps or pgrep. For processes use sweetmon (curl localhost:8765/api/now -> procs.by_cpu) or pa snap; pa oslog PROC for one process's log.
Evidence: pa sh 'ps -A' -> toybox: Unknown command ps (2026-11-30)

### L2 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
The phone shell has no ifconfig, ipconfig, netstat, cmp, diff or ps (not in toybox-full either; tr is there). For network smoke use /var/local/bin/nettest (DNS + TCP + HTTPS 200 against apple.com) and /var/local/bin/pdptest list | ping N [COUNT] (cellular pdp_ip interfaces). To compare files, cat them to the host (pa sh 'cat F' > local) and diff there.
Evidence: GPU-30 2026-12-12 rgpu30a: 'sh: 1: ifconfig/ipconfig/cmp: not found', 'toybox: Unknown command ps/diff'; nettest HTTPS 200; pdptest list showed pdp_ip0 up (ping 0 3: 0/3 replies, no baseline yet)

### L3 · 2026-12-12 01:15 · HK-09/claude · rgpu30a (FEDA2604) · observed
/var/local/bin/psx is the phone's process lister (pid ... comm columns; pa's bbd_age uses it); ps itself is in neither toybox nor toybox-full.
Evidence: tools/agent/pa bbd_age(): ssh 'date; /var/local/bin/psx; ...'; 2026-12-12 'toybox: Unknown command ps' on rgpu30a
