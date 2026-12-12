# Learnings: tools

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn tools --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-11 19:31 · GPU-28/claude · rtr-0060 (A58D607E) · observed
pa session always refuses with "session: the phone is busy:  (wait, or --no-lock)" (empty owner): pa dispatches session under palock --class perf, which already flocks /tmp/pa-phone.lock (legacy bridge), then pa-session.sh opens the file again and flock -n fails against its own parent. Workaround: pa session NAME SECS --no-lock (the parent still holds phone, screen and perf locks). Fix: pa-session.sh should skip its flock when PA_LOCK_HELD/PA_INNER_LOCKED shows the perf lock.
Evidence: GPU-28 2026-12-11: two refusals with flock -n free from a fresh shell; palock.py step 3 opens /tmp/pa-phone.lock for kind perf; --no-lock run recorded fine
- CONTRADICTED 2026-12-12 02:43 by GPU-31/claude on rtr-0062 (FEDA2604): fixed by GPU-31, merged into main 1dfcc3db (2026-12-12): see tasks/GPU-31.md

### L2 · 2026-12-11 20:20 · GPU-28/claude · rgpu28c (5C8336AD) · observed
pa train boot fails for every agent since HK-07 (pre-push owner gate, 2026-12-11 14:07): train.py publish_train_ref pushes refs/trains/rtr-NNNN into the local repo with git push, and the pre-push hook refuses any agent push, even to the local path. Nothing reaches the phone. Workaround that pushes nothing: pa cycle NAME builds/xnu/<built kernel dir> <verified base image, e.g. the running rtr-NNNN>. Fix needed: train.py should publish with git update-ref (local ref, no push) or the hook should allow a push whose remote is the repo itself.
Evidence: GPU-28 2026-12-11 19:56: pa train boot traceback publish_train_ref -> pre-push REFUSED; pa cycle rgpu28a/b/c from builds/xnu/task_GPU-28-* on base rtr-0060 booted verified
- CONTRADICTED 2026-12-12 02:43 by GPU-31/claude on rtr-0062 (FEDA2604): fixed by GPU-31, merged into main 1dfcc3db (2026-12-12): see tasks/GPU-31.md

### L3 · 2026-12-11 20:20 · GPU-28/claude · rgpu28c (5C8336AD) · observed
Background builds started from a one-shot wsl -e bash -lc (pa build -> lb_bg setsid nohup) can die with the WSL session: the log stays 0 bytes. Run lb.sh build xnu REF attached (in a background shell task) instead.
Evidence: GPU-28 2026-12-11 19:49: builds/logs/build-xnu_task_GPU-28-20261211-194936.log 0 bytes, no build running; attached lb.sh build xnu task/GPU-28 rc 0 in 13 s
- CONTRADICTED 2026-12-12 02:43 by GPU-31/claude on rtr-0062 (FEDA2604): fixed by GPU-31, merged into main 1dfcc3db (2026-12-12): see tasks/GPU-31.md

### L4 · 2026-12-11 21:27 · GPU-28/claude · rgpu28c (5C8336AD) · observed
NTKFaceSnapshotService (watch-face snapshots) aborts (sig 6, same pc/bt twice) during a replay of gpu28-manual around the App Store / Wikipedia stretch on the sysmem baseline; 2 crashes tripped it to SweetMetal2 (pa fallback). Not caused by GMEM switches (crashed before they were set).
Evidence: GPU-28 klog-1797016664 [3525.474] and [3547.424] CRASH NTKFaceSnapshotS[1383/1385] sig 6 pc 0x1d2a17198; HM FALLBACK at [3550.052]
