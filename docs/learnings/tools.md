# Learnings: tools

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn tools --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-11 19:31 · GPU-28/claude · rtr-0060 (A58D607E) · observed
pa session always refuses with "session: the phone is busy:  (wait, or --no-lock)" (empty owner): pa dispatches session under palock --class perf, which already flocks /tmp/pa-phone.lock (legacy bridge), then pa-session.sh opens the file again and flock -n fails against its own parent. Workaround: pa session NAME SECS --no-lock (the parent still holds phone, screen and perf locks). Fix: pa-session.sh should skip its flock when PA_LOCK_HELD/PA_INNER_LOCKED shows the perf lock.
Evidence: GPU-28 2026-12-11: two refusals with flock -n free from a fresh shell; palock.py step 3 opens /tmp/pa-phone.lock for kind perf; --no-lock run recorded fine
