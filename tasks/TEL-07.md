# TEL-07: MMS send and receive

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/TEL-07` (worktree `~/wt/TEL-07`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 3/5 / 3/5 |
| Estimate | 2-4 agent-days |
| Phone use | heavy |
| Owner needed | Owner sends an MMS to the port and receives one (SFR data cap: tiny images). |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-08 (second PDP context) |
| Kernel changes | commits on `task/TEL-07` in `xnu/src` (no patch numbers any more); old reserved range none (no kernel patches expected; ask the coordinator if you need one) |

## Read
- claude/redfin-status-2026-11-17-celldata-WORKING.md
- claude/redfin-p4-data-design-2026-11-12.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Never tried. Cell data runs natively through CommCenter (11-17). MMS needs a second PDP context on the MMS APN (operator bundle config), started by CommCenter on demand, and a route for that context through our IPA data path.

## Goal
Messages sends and receives an MMS (picture) over cellular.

## Steps
1. Check how many PDP contexts / data calls our kernel data path (IPA, WDS, rmnet muxing) supports at once; MMS usually needs its own mux id.
2. Try an MMS receive first (owner sends a small image); watch CommCenter oslog for the MMS context activation and failures.
3. Fix on the kernel data path side (second mux channel, route) as needed. Keep transfers tiny.

## Done when
One MMS each way.

## Stop and report if
Anything that needs patching CommCenter: forbidden.

## Result log
