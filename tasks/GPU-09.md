# GPU-09: GPU perf tooling: ir3sweep, mosaic gate, tprobe/tsample, and handbook guide

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-09` (worktree `~/wt/GPU-09`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/GPU-09` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-04 14:57 GPU-09/antigravity [rstr07c (1C3955FB)]: merged: b3afd308 (tools+docs only, verified on rstr07c). Added ir3sweep.cpp/.sh + ir3sweep-diff.py (135/141 QuartzCore shaders swept in 387ms on WSL for A620), mosaic.sh (16/16 exact 64-bit FNV-1a pass across HM_GMEM_BINNING=1, HM_FILL2D=1, HM_GMEM=2 in 12s with 0 backboardd restarts), tprobe/tsample + tsample-top.py (verified live on backboardd pid 66), and docs/redfin/gpu-perf-guide.md linked from docs/README.md, docs/build-and-test.md, and docs/tools.md.
