# DSP-04: Destination scalers (DS0/DS1) for a 375 pt canvas with both VIG pipes free

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/DSP-04` (worktree `~/wt/DSP-04`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/DSP-04` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-05 16:51 DSP-04/claude [rdsp02d (218D689C)]: Read-only probe on rdsp02d (218D689C) via /dev/pmem, screen on, no faults after: MDP dest-scaler top 0x0ae61000 HW_VERSION(+0x10)=0x10000000, OP_MODE(+0x00)=0 (DS0/DS1 off, unused by ABL). DS0 0x0ae61800 and DS1 0x0ae62000 each hold a QSEED block identical in layout to VIG0+0xa00: version 0x3000 (QSEED3LITE, same as VIG), reset defaults (steps 0x200000, enable bit clear, +0x04=0x61000000). So: present, clocked, readable, same scaler type our kernel already programs on VIG. Not yet shown: that DS downscale works on the LM output path (needs a write test: DS_TOP op-mode + per-LM QS steps 563->540 / 2436->2340 with LM width = canvas half). Dumps: logs/ds-probe-1205/. Next: owner go for the write test (p mdp take/restore, display may blank until restore).
