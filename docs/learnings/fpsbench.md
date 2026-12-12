# Learnings: fpsbench

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn fpsbench --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 12:27 · GPU-01/claude · rsys02 (E44DB69C) · observed
After sweetctl render (backboardd restart) the phone sits on the lock screen, and fpsbench's pages phase then reads 0 fps (home-page check sees the lock screen). Run pa wake (its up-swipe unlocks) and pa key 3, settle ~20 s, then fpsbench.
Evidence: fpsbench2.tsv gpu01-p0-A-113754/114354 pages 0.0 (chk dark/other); 114824 after pa wake: pages 33.7

### L2 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
Compare fpsbench runs only within one boot, and check each phase's active-frame count before reading percentages. On a long-up boot (rgpu28c), 'settings' showed 366-398 'ring' hitches and 3-8 % on-time in every run; after a reboot the same phase ran 97.4 %. A phase with a tiny active count means the gesture missed (360 pt run: cc 2 frames, pages 779 vs 78-208), and that run is void, not a win.
Evidence: pa benchsum gpu30_base gpu30_u500 gpu30_375_u500 gpu30_360_u500 gpu30_rgpu30a (2026-12-11/12)
