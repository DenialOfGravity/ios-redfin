# MED-02: Camera: Time-lapse crash loop

| | |
|---|---|
| State | paused |
| Owner | unassigned |
| Branch | `task/MED-02` (worktree `~/wt/MED-02`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 2/5 / 3/5 |
| Estimate | 2 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-05 |
| Kernel changes | commits on `task/MED-02` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md (Open issue 2)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Time-lapse mode: mediaserverd crash loop while building the still-image pipeline (a camera-port issue); it also trips the Metal crash counter.

## Goal
Time-lapse records and plays.

## Steps
1. Reproduce once; get the crashing thread backtrace (crash report in /var/mobile/Library/Logs/CrashReporter).
2. Find which capability our camera device advertises wrongly for the time-lapse graph (formats, still-image settings) and fix the plug-in.
3. If the crash is in Metal code: NEEDS GEMINI.

## Done when
A 30 s time-lapse plays in Photos.

## Result log

- 2026-11-30 00:00 migration: report is in tasks/MED-01.md (joint report); state paused: cause located, not fixed, see the report in MED-01
