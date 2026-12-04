# Learnings: gpu

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn gpu --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 22:15 · GPU-11/antigravity · rgpu10a (E2610C69) · observed
Maps allocates a 42.2 MB MSAA render target every frame; Maps:HM_RT_CACHE=24 cannot fit it and thrashes the kernel GPU pool (~1.5 GB/s) until ENOMEM (141 refused textures/copies). Maps:HM_RT_CACHE=64 + HM_RT_CACHE_IDLE_S=10 + HM_GMEM=auto,128 + HM_GMEM_DEPTH=1 eliminates all OOM refusals and cuts hitches 112->77 and p95 44.4->33.3 ms.
Evidence: GPU-11 klog pool trace + warm/cold Maps kernel pacing dumps on rgpu10a
