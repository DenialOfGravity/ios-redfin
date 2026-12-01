# GPU-02: Bench v4: frame consistency during interaction (per-frame pacing ring) and app open/close animations, via pa and the MCP

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-02` (worktree `~/wt/GPU-02`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/GPU-02` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-01 12:59 GPU-02/claude [rsys02 (E44DB69C)]: merged: 7619f924 into main (tools only, no image). fpsbench v4: per-frame pacing ring on for the run (kern.sweet_pace_trace 13, restored after), dumped after every phase; Settings opened by its icon (cold), closed by the home gesture, opened warm, scrolled, closed; bench-pace.py per-phase consistency of interaction frames -> logs/bench-pace.tsv; pa benchsum LABEL...; MCP: fpsbench in LONG_PA_ACTIONS (pa_run returns a job after 90 s; the running MCP server needs a restart to pick it up). Checked on rsys02: direct run gpu02-v4-test-125150 and through pa gpu02-v4-pa-125611: 5162/5299 frames, 0 incomplete, ring lost 132 -> 0 after the extra dumps; the two runs agree within ~2 points on-time per phase (pages 58.4/56.2%, open 44.9/45.5%, open2 18.2/18.5%, settings 93.7/93.4%, cc 50.3/56.8%).
