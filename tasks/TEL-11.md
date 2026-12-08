# TEL-11: Mobile data activation retry storm (CommCenter ~290 % CPU, phone at 75-78 °C)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Priority | - |
| Branch | `task/TEL-11` (worktree `~/wt/TEL-11`) |
| Value / complexity | 5 / 3 |
| Phone use | light (read-only diagnosis first; one owner action) |
| Owner needed | yes: toggle Cellular Data off/on once (step 1); confirm the SIM's data plan still has allowance |
| Depends on | nothing |
| Related | TEL-07 / TEL-08 (more PDP contexts on the same WDS path), TEL-04 / TEL-06b (kernels booted around when it was seen) |
| Kernel changes | commits on `task/TEL-11` in `xnu/src` |

## Problem (seen 2026-11-30 21:30, image `rtel06b`, kern.uuid `67268D98…`, uptime 3.3 h)

- All 8 cores 96-100 % busy, load average 27-39, temp max 75-78 °C (thermal state still 0).
- sweetmon `procs.by_cpu`: CommCenter **~290 %** (25 threads, only ~1-3 wakeups/s: spinning, not
  interrupt-driven), awdd 35-113 %, wifid 32 %, imagent 27 %, WirelessRadioManagerd 26 %,
  identityservicesd 26 %, locationd 23 %, SpringBoard 17 %. Every one of these is a CommCenter client.
- `pa oslog CommCenter 15` (`logs/oslog/CommCenter-1130-213506.txt`): **6148 lines in 15 s**, 27 failed
  activations of the internet PDP context (IPv4) in 15 s (~1.8/s):
  `qmiOnline(... <activation failure 2>)` -> `handleContextActivateError` -> `handleStartFailure` ->
  `cleanupFailedConnection: failed to reactivate` -> `Internet connection state changed to kInactive` ->
  `Sent notification to 12 (of 47) clients` -> clients re-query (`kRegistrationGetProperty` x330,
  wifid x145) -> CommCenter retries immediately.
- Every cycle has one WDS request/response, message `0x0027`, and the response is a QMI failure:
  `01 13 00 80 01 03 02 xx xx 27 00 07 00 02 04 00 01 00 05 00` = WDS (svc 0x01) client 3, response,
  msg 0x0027, result TLV: result 1 (FAILURE), **error 0x0005**. Per libqmi's tables 0x0027 is
  *WDS Create Profile* and 0x0005 is *CLIENT_IDS_EXHAUSTED*. **Unverified**: check both against the
  modem's QMI definitions before building on them.
- `dumpDataStatusIfDifferent: ... dataAtt=1 ... roam=1 ... tech=7`: attached, roaming flag set.
- Cell data was working on 2026-11-17 (`claude/redfin-status-2026-11-17-celldata-WORKING.md`), so this
  is a regression or a changed network/SIM condition.

Not part of this task but seen in the same snapshot: mediaserverd and Maps fell back to SweetMetal2
(crash trip, 55-80 h ago). See `pa fallback`.

## Hypotheses (test in this order)

1. **The retry storm is the heat.** Cellular Data off should drop CommCenter to ~0 % and temps
   within minutes. Cheapest test; confirms the whole chain.
2. **Modem-side resource exhausted.** Repeated *Create Profile* (or WDS client allocation) without a
   matching delete/release fills the modem's table, so every new attempt fails at once. Check: WDS
   *Get Profile List* count, WDS client ids in use (our kernel QMI mux / `kern.sweet_qmux_*`),
   whether a modem restart (or `pa` to airplane mode and back) makes the first attempt succeed.
3. **Kernel data path regression** since 11-17 (IPA / rmnet / QMI mux patches in the TEL-04..06b range):
   bisect by booting the last image known to have working data (from `state` snapshots or
   `builds/xnu/`) and checking whether the first activation succeeds.
4. **Network side** (roaming flag, plan/allowance, APN): only after 1-3; would show a network reject
   cause in the WDS *Start Network* reply rather than a local QMI error.

## Steps

1. Snapshot: `pa snap`, `pa oslog CommCenter 15`, `pa klog --grep 'qmi|wds|ipa|rmnet' --last 300`.
2. Owner turns Cellular Data **off**: re-snapshot after 2 min (CPU per process, temps). Then **on** again:
   capture the first activation attempt in full (`pa oslog CommCenter 30 --raw`) to see whether the
   very first one fails or only the retries.
3. Decode the WDS exchange around the first failure (request TLVs too); find which call returns 0x0005.
4. Test hypothesis 2 (profile list / client ids), then 3 (bisect kernels) as needed.
5. Fix where it belongs: in our kernel QMI/WDS path or phone-side config. **Do not patch CommCenter.**
   If the root cause is outside our control, a kernel-side guard that stops the tight loop
   (rate-limit or a clean, final error the stack backs off on) is acceptable as a mitigation; say so.

## Done when

- Mobile data connects again (`pa sh 'ping -c 3 -I pdp_ip0 1.1.1.1'` or a page loads with Wi-Fi off), **or**
  the cause is shown to be outside the port and the loop is contained.
- With the phone idle and the screen off for 10 min: CommCenter < 5 % CPU, no process > 20 %, temp max
  < 50 °C. Numbers in the result log.

## Stop and report if

- The fix needs CommCenter changes, flashing modem firmware, or changing modem NV items.
- Hypotheses 1-4 are all ruled out.

## Result log

(append dated entries below: what was run, exact results, kernel/image, open questions)
- 2026-12-08 17:26 TEL-11/mcp [rsv05c (68A93C14)]: Resolved alongside TEL-12 (aa8a5ffd: real ABM boot, patch-free CommCenter, pdp_ip0 + IPA stage 2 + cellular_connect_ok=1, 10-min smoke 1.3% CPU / 49.8 C max) and TEL-13 (82121633: native baseband DT name + MobileGestalt rebuild, cellularRadioCapabilityEnabled=YES, IPA rx 202 / tx 335 pkts). Verified across all 117 December netlogs (2026-12-01..08): zero WDS 0x0027/0x0020 errors, clean pdp_ip0 activation (2 call-up events per boot) with no retry storm across multi-hour runs (up to 17.5 h). Closing per owner.
