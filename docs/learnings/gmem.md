# Learnings: gmem

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn gmem --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 21:30 · GPU-03/claude · rdsp01a (0944DF45) · observed
GMEM on the A620 pays only for passes with few draws: CA's full-screen passes (~40 draws, ~38 tiles at 1125x2436) are much slower in tiles even with the load skipped, because every draw is replayed per tile (CP ~12 us a draw). hmbench W7 (4 textured layers: 1.7 -> 0.6 ms a layer in tiles) does not transfer.
Evidence: GPU-03 46f411aa HM_GMEM_COVERED: v4 bench gpu03-cov0 vs gpu03-cov1, settings gpu p50 4.4 -> 15.4 ms, pages on-time 72.9 -> 53.6%

### L2 · 2026-12-02 01:19 · GPU-05/claude · rdsp01a (0944DF45) · observed
CoreAnimation's home pass (1125x2436) draws into and framebuffer-fetches a MEMORYLESS BGRA8 colour attachment a1; in sysmem that is a full-size linear buffer costing ~2.9 ms of a 6.9 ms pass. HM_UBWC_MEMLESS=1 (plug-in) makes it UBWC: pass -> 5.5 ms. HM_MEMLESS_LOG=1 lists each pass class's attachments.
Evidence: GPU-05: logs/hmt/gpu05-prof-1201-2357 vs gpu05-memless1-prof-1202-0019 (drawcost.py), v4 gpu05-memless0/1
