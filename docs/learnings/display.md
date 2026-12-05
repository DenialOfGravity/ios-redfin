# Learnings: display

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn display --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-05 16:17 · DSP-02/gemini · rdsp02d (218D689C) · observed
SM7250 DMA0/DMA1 Source Split 1:1 scanout (DSP-02): TOP dynamic clocks (0x12ac/0x12b4/0x12bc bits 11:8=0xc) and SMMU SMR3 are already enabled by ABL; copy 5 QoS LUT regs (+0x60/+0x64/+0x74/+0x78/+0xf4) from VIG0 before first use, stage via CTL_LAYER bits 20:18 (DMA0) / 23:21 (DMA1), flush via BIT(11)/BIT(12), skip QSEED regs for p>=2. Auto-enabled (kern.sweet_mdp_layers |= 8) when sweetfb_native=1 (sweetfbx |= 0x200), freeing both VIG0 and VIG1 scalers.
Evidence: rdsp02c/rdsp02d klog: dma1 204/99/144 + dma2 110/110 (Camera/Photos), CTL0 0x01080000, 0 UBWC err, VIG0+VIG1 free (merge 90e2022b)
