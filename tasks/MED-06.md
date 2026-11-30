# MED-06: Speaker sound quality (tuning / CS35L41 DSP)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/MED-06` (worktree `~/wt/MED-06`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | light |
| Owner needed | Owner listening tests. |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-04 |
| Kernel changes | commits on `task/MED-06` in `xnu/src` (no patch numbers any more); old reserved range 1600-1609 |

## Read
- claude/redfin-later-list.md (Speaker entry)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Speaker rattly and hollow. Likely iOS's iPhone X speaker tuning (virtual bass, EQ, BuzzKill, speaker protection fed zeros, 43 Hz pilot) on different hardware. Test switches on branch ws-speaker-tune 48b15b5 (prefill/atten/hpf/swap/mix via /private/var/local/speaker-tune), never merged. Bigger fixes: a redfin speaker tuning file, or a CS35L41 DSP firmware loader (firmware on the PC under recon/fw-adsp/fw).

## Goal
Speaker sounds like the Pixel's (owner judgement), loud without rattle.

## Steps
1. Rebase ws-speaker-tune onto the current audio line; owner A/B with each switch.
2. If the amp runs without its DSP firmware (bypass mode), load the CS35L41 protection/tuning firmware (from the owner's own dump, never git) in the kernel amp driver.
3. Find where the iPhone X tuning comes from (audio tuning plists in /System/Library/Audio/Tunings) and whether a neutral tuning can be selected via our device identity/properties rather than editing Apple files.

## Done when
Owner says it sounds right.

## Stop and report if
Editing Apple tuning files: ask first.

## Result log
