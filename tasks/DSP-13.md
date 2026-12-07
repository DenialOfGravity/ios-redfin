# DSP-13: Fix HDR10 display freeze ('w30r' VIG0 + fallback scanout) and backboardd CPU bottleneck (GPU P010 format-543 decode)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/DSP-13` (worktree `~/wt/DSP-13`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/DSP-13` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-07 13:49 DSP-13/owner [rdsp13a (1BD0A572)]: Fixed physical display freeze via SM7250 VIG0 hardware + fallback 'w30r' scanout (rdsp13a, not-fitted 143->0, 286/286 direct latched) and moved format 543 P010 decode onto Adreno 620 GPU via p010_decode.ll (60 fps GPU decodes, FIQCA 342/359 displayed, swap->latch 62->15.8 ms, drift 0). Merged to main.
