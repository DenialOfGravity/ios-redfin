# Learnings: fpsbench

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn fpsbench --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-01 12:27 · GPU-01/claude · rsys02 (E44DB69C) · observed
After sweetctl render (backboardd restart) the phone sits on the lock screen, and fpsbench's pages phase then reads 0 fps (home-page check sees the lock screen). Run pa wake (its up-swipe unlocks) and pa key 3, settle ~20 s, then fpsbench.
Evidence: fpsbench2.tsv gpu01-p0-A-113754/114354 pages 0.0 (chk dark/other); 114824 after pa wake: pages 33.7

### L2 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
Compare fpsbench runs only within one boot, and check each phase's active-frame count before reading percentages. On a long-up boot (rgpu28c), 'settings' showed 366-398 'ring' hitches and 3-8 % on-time in every run; after a reboot the same phase ran 97.4 %. A phase with a tiny active count means the gesture missed (360 pt run: cc 2 frames, pages 779 vs 78-208), and that run is void, not a win.
Evidence: pa benchsum gpu30_base gpu30_u500 gpu30_375_u500 gpu30_360_u500 gpu30_rgpu30a (2026-12-11/12)

### L3 · 2026-12-13 13:19 · GPU-34/antigravity · rtr-0062 (FEDA2604) · observed
GPU-34 Part B pacing-ring analysis (gpu31-p3-opt-024445): 84/101 (83%) of pages hitches and 8/14 cc hitches occur 600-1600 ms after finger lift (v=3 30Hz / v=8 11Hz SpringBoard settle trickle with gpu=0.2-1.3 ms), where display-thread runnable wait disp_w=3.1-3.8 ms trips bench-pace.py's dwb+dwl>3 rule so they are classified as thread hitches instead of settle. During active swipe+snap (down or up<=600ms), pages is already 92.3% on-time (612/663, 17 hitches).
Evidence: GPU-34 klog-1797116468.txt gpu31-p3-opt-024445 active/settle breakdown (tasks/GPU-34.md)
