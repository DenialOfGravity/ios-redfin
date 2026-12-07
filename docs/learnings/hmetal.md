# Learnings: hmetal

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn hmetal --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-07 19:46 · DSP-14/owner · rdsp13a (1BD0A572) · observed
On Apple AGX, MTLTextureDescriptor.rotation (1..3) rotates render-target rasterization only while shader sampling (setFragmentTexture:) reads the unrotated IOSurface in unrotated IOSurface UVs; turned HakiosMetalTextures must flush pending turned draws into _turnedSurface and bind _turnedSurface when sampled
Evidence: backboardd-2422.hmt C 1406 P 8/9 Brightness Slider UVs (206..918/1125, 1245..1452/2436) & frame 1648 CC close; fixed in f2b5e542
