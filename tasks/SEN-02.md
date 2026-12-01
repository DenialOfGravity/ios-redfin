# SEN-02: True Tone feasibility

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SEN-02` (worktree `~/wt/SEN-02`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 2/5 / 3/5 |
| Estimate | 2 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | SEN-01 |
| Overlaps (coordinate) | SEN-03 |
| Kernel changes | commits on `task/SEN-02` in `xnu/src` |

## Read
- claude/redfin-settings-and-nightshift-2026-11-16.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Owner: True Tone only if the colour light sensor's channels can be read; otherwise drop it. TCS3701 has R, G, B, Clear, Wideband channels; unknown whether the ADSP passes them or only lux.

## Goal
Yes/no with evidence: can we read colour channels (from the ADSP SEE stream or directly), and what iOS needs for True Tone (CoreBrightness colour ALS fields + the display white-point path).

## Steps
1. Check the SEE sensor attributes for the ambient_light sensor (stock registry in PF/Stock) for RGB output.
2. Report. Implement only if trivial after SEN-01.

## Done when
Decision report.

## Result log
- 2026-12-01 08:38 HK-tools/claude [rsys02 (E44DB69C)]: owner confirmed 2026-12-01: True Tone works on the phone (TCS3701 colour channels reach CoreBrightness). Nothing left to decide.
