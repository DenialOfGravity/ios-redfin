# Learnings: toybox

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn toybox --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 22:29 · HK-tools/claude · rtel06b (67268D98) · observed
The phone's toybox has no ps or pgrep. For processes use sweetmon (curl localhost:8765/api/now -> procs.by_cpu) or pa snap; pa oslog PROC for one process's log.
Evidence: pa sh 'ps -A' -> toybox: Unknown command ps (2026-11-30)
