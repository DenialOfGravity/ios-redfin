# Learnings: gmem

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn gmem --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 21:30 · GPU-03/claude · rdsp01a (0944DF45) · observed
GMEM on the A620 pays only for passes with few draws: CA's full-screen passes (~40 draws, ~38 tiles at 1125x2436) are much slower in tiles even with the load skipped, because every draw is replayed per tile (CP ~12 us a draw). hmbench W7 (4 textured layers: 1.7 -> 0.6 ms a layer in tiles) does not transfer.
Evidence: GPU-03 46f411aa HM_GMEM_COVERED: v4 bench gpu03-cov0 vs gpu03-cov1, settings gpu p50 4.4 -> 15.4 ms, pages on-time 72.9 -> 53.6%

### L2 · 2026-12-02 01:19 · GPU-05/claude · rdsp01a (0944DF45) · observed
CoreAnimation's home pass (1125x2436) draws into and framebuffer-fetches a MEMORYLESS BGRA8 colour attachment a1; in sysmem that is a full-size linear buffer costing ~2.9 ms of a 6.9 ms pass. HM_UBWC_MEMLESS=1 (plug-in) makes it UBWC: pass -> 5.5 ms. HM_MEMLESS_LOG=1 lists each pass class's attachments.
Evidence: GPU-05: logs/hmt/gpu05-prof-1201-2357 vs gpu05-memless1-prof-1202-0019 (drawcost.py), v4 gpu05-memless0/1

### L3 · 2026-12-04 20:41 · GPU-10/antigravity · rgpu10a (E2610C69) · observed
Hardware binning (hakios_metal_cb_set_gmem_binning) is already enabled by default in HakiosMetalCA.orig.m:5146 (HM_GMEM_BINNING env switch dropped in 754e7a2e). On Adreno 620, binned GMEM cuts textured linear passes W10/W12 by 10-22.5% (UCHE -44%), but raising backboardd's HM_GMEM cap from auto (8 tiles) to auto,64 regresses live UI pacing (CC 83.6->81.2%, open 84.7->80.6%, pages 83.8->83.0%) because CA's display and memoryless surfaces are already UBWC-compressed in sysmem.
Evidence: GPU-10: perfrun.sh W5/W8/W10/W12; benchsum gpu10-p1p3 vs gpu10-gmem64 (3 runs each, rkmv01d)

### L4 · 2026-12-11 21:27 · GPU-28/claude · rgpu28c (5C8336AD) · observed
Re-test of GPU-03 HM_GMEM_COVERED=1 + HM_GMEM_UBWC=1 (backboardd) with hardware binning on (default since GPU-10), on a replay of a real 3-min owner session (replay-bench, same stretch 0-96 s, each after a render restart): still clearly slower. homescreen on-time 84.4 -> 72.2 %, hitch/100 1.9 -> 4.7, frames with GPU > 1 vsync 9.8 -> 31.0 %, GPU/frame p50 6.1 -> 8.5 ms; Safari 82.1 -> 74.1 %, Settings 94.3 -> 71.8 %. Binning does not rescue tile mode for CA composition on the A620; the remaining lever is fewer/cheaper full-screen sysmem passes.
Evidence: GPU-28 2026-12-11 rgpu28c: logs/replay-bench/ab_sys-210948 vs ab_gmem-211650 (bench-pace, ab_sys cut at ab_gmem divergence 96.2 s)

### L5 · 2026-12-13 17:09 · GPU-35/antigravity · rtr-0062 (FEDA2604) · observed
L5 (GPU-35): low-draw UBWC GMEM (HM_GMEM_COVERED>=2 + HM_GMEM_UBWC=1 on 2-4 draw passes with Idst + HM_MEMLESS) regresses +0.59 to +1.16 ms/pass on A620 due to bin/resolve overhead; keep low-draw passes in sysmem.
Evidence: logs/analyses/gpu35/ab-t2-b/ and GPU-35 task log
