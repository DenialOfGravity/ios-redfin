# Learnings: sensors

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn sensors --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-10 12:01 · SEN-05/pi · rtr-0051 (4497E61E) · observed
Qualcomm SEE batch_spec with batch_period <= sample_period or explicit flush_period == batch_period triggers redundant periodic SNS_MSG_FLUSH_EVENT (msg_id 129) wakeups; omit batch_spec whenever batch_period_us <= 1e9/hz_mhz and omit flush_period unless flush_period > batch_period.
Evidence: SEN-05 A/B on rtr-0050 vs rtr-0051: accel at 50 Hz (20ms) with iOS BatchInterval=10ms + flush_period=10ms caused +639 QRTR wakeups/+1047 flush events in 10s; gating batch_period > sample_period and omitting flush_period reduced extra flushes to 0 while 1s screen-off batching cut QRTR wakeups 96.4% (223 -> 8 in 8s).
