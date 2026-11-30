# SYS-04: Siri: re-test on the native Metal path

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-04` (worktree `~/wt/SYS-04`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 2/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | Gemini (Metal) |
| Kernel changes | commits on `task/SYS-04` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- claude/redfin-later-list.md (Siri entry)

## Where it stands (2026-11-26; verify on the phone before relying on it)
11-09: holding power for Siri crashed SpringBoard (unrecognized selector in -[SUICOrbView _drawSiriFrame:]) on SweetMetal2. SpringBoard now runs on HakiosMetal ('metal: all on hm'). Not re-tested since.

## Goal
Know whether Siri works now; if not, the exact failing call and which layer owns it.

## Steps
1. Hold the side button (`pa key` long press; check `pa help key`) on the current default; watch CRASH lines and SpringBoard/assistantd oslog.
2. If a Metal/MPS method is missing or a draw is refused: collect the selector/pipeline and hand it over (NEEDS GEMINI). Don't change HakiosMetal.
3. If it fails elsewhere (audio input route, network, assistantd entitlements), dig one level and report.
4. Siri needs network: check Wi-Fi is up first.

## Done when
Siri UI opens and listens without a crash, or a clear owner-of-the-fix with evidence.

## Stop and report if
Any HakiosMetal change.

## Out of scope
Apple account / server-side Siri activation issues: report only.

## Result log
