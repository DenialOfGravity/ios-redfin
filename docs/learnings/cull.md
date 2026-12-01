# Learnings: cull

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn cull --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 20:26 · GPU-03/claude · rdsp01a (0944DF45) · observed
HM_CULL victim/cover boxes must use the pixel-centre rule (ceil(x-0.5-eps) .. floor(x-0.5+eps)+1, eps 1/64), not floor-1/ceil+1: CA's dirty-rect fills sit on whole pixels and the 1-px spare kept every one of them from being culled under the wallpaper's scissored first fill
Evidence: logs/gpu03-prefix-live.log vs gpu03-prefix-fix.log: covered leading fills 0/616 -> 438/468; v4 bench gpu03-base vs gpu03-cullfix
