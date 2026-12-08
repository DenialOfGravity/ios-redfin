# Learnings: camera

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn camera --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-08 01:39 · MED-04b/antigravity · rmed04b (002FFAF1) · observed
Titan 175 ICP A5 runs cleanly from on-demand XNU wired kernel pages (sweet_vmmu_alloc_kbuf) mapped into an Apps-SMMU translating bank with AP=00 privileged-only fw PTEs at IOVA 0 and 0 carve-outs, while sharing Titan top/PLL0/slow_ahb/camnoc_axi/cpas_ahb/GCC AXI and SMMU bank allocation concurrently with Camera IFE via sweet_cam_common_get/put + sweet_cam_smmu_lock.
Evidence: MED-04b rmed04b (f9d11bd9a2, 2026-12-08): 35 ms boot probe + 17-18 ms repeat probes, GIC SPI 463 INTID 495 irqs=3-4, CB10/CB11 concurrent IFE+ICP, 0 SMMU faults, 0 B idle RAM.
