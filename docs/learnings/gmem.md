# Learnings: gmem

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn gmem --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 21:30 · GPU-03/claude · rdsp01a (0944DF45) · observed
GMEM on the A620 pays only for passes with few draws: CA's full-screen passes (~40 draws, ~38 tiles at 1125x2436) are much slower in tiles even with the load skipped, because every draw is replayed per tile (CP ~12 us a draw). hmbench W7 (4 textured layers: 1.7 -> 0.6 ms a layer in tiles) does not transfer.
Evidence: GPU-03 46f411aa HM_GMEM_COVERED: v4 bench gpu03-cov0 vs gpu03-cov1, settings gpu p50 4.4 -> 15.4 ms, pages on-time 72.9 -> 53.6%
