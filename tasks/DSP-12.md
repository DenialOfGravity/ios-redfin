# DSP-12: Fix backboardd HDR tonemap crash (SweetSurface bulk attachments + state+0x28)

| | |
|---|---|
| State | doing |
| Owner | DSP-12/antigravity |
| Branch | `task/DSP-12` (worktree `~/wt/DSP-12`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/DSP-12` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-07 00:39 DSP-12/antigravity [rdsp10a (3DDB106E)]: starting: fix backboardd SIGSEGV in CA::HDRProcessorInternal::tonemap_surface_internal (IOSurfaceCopyAllValues returned NULL because state+0x28 stayed 0)
