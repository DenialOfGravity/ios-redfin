# MED-04a: Camera back end M0: ICP/BPS/IPE desk work

| | |
|---|---|
| State | done |
| Owner | MED-04a/gemini |
| Branch | `task/MED-04a` (worktree `~/wt/MED-04a`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 4/5 / 4/5 |
| Estimate | 3-5 agent-days |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-04b, KMV-06 |
| Kernel changes | commits on `task/MED-04a` in `xnu/src` |

## Read
- claude/redfin-camera-hw-isp-research-2026-11-18.md
- PF/logs/research/camera-backend-re-2026-11-21.md (on disk; read with targeted sections)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Camera runs through the IFE (front end) with our own processing; no hardware noise reduction/sharpening (BPS/IPE). 11-21 research: feasible: ICP firmware carries full DWARF, no TZ auth, the striping library runs under Unicorn on the PC. Milestones M0 (header + striping, desk) -> M1 ICP alive -> M2 one IPE pass -> M3 replayed vendor IQ. PRIVATE work: vendor-derived, stays in the private overlay, never in the public repo.

## Goal
M0: the HFI/ICP message structures and the per-frame striping/config payload generated on the PC for one fixed IPE pass (e.g. NV12 1080p, NR off), validated against what the firmware's DWARF types say.

## Steps
1. Work only from the owner's own phone's dumped binaries (PF/Stock / recon), never leaked CamX source.
2. Run the striping lib under Unicorn for one IPE config; dump the payload; document each structure.
3. Write a host-side generator (private overlay) that emits the same payload without the vendor lib, if possible.

## Done when
Generator output byte-matches the vendor lib for 2 configs.

## Out of scope
Touching the phone (M1).

## Result log
- 2026-12-06 01:09 MED-04a/gemini [rdsp06h (C2481E92)]: starting: M0 desk work - DWARF striping struct layout, Unicorn ground-truth dumps, and standalone host-side generator in private/camera (no phone lease)
- 2026-12-06 01:31 MED-04a/gemini [rdsp06h (C2481E92)]: done (desk-only, no phone lease): committed standalone Titan 175 IPE striping generator and DWARF-validated headers/spec to local-only private/camera (af72ef1; nothing added to public repo). Verified with cc -std=c11 -O2 -Wall -Wextra -Werror (34 DWARF _Static_asserts pass) and icp_stripe_gen.py --check-c: Python 28/28 and C11 28/28 exact byte-for-byte matches (0 diffs across outBufSize and exact blMemSize) against vendor lib under Unicorn across 1080p copy (t0/t5), 2x/1.5x/10x/12.6x downscales, 12MP, 4K dual DISPLAY+VIDEO, aspect-ratio crops, batch=4, UBWC NV12, and 1..4 stripe boundaries. Phone untouched; ready for MED-04b.
