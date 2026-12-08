# TEL-09: Visual Voicemail revisit

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/TEL-09` (worktree `~/wt/TEL-09`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 1/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/TEL-09` in `xnu/src` |

## Read
- memory note: vmd stopped 2026-10-29, revisit when telephony works

## Where it stands (2026-11-26; verify on the phone before relying on it)
vmd (Visual Voicemail) was stopped on 10-29 because it looped. Telephony now works natively.

## Goal
Know whether vmd runs cleanly now (re-enable it) or still loops and why; on non-Apple-carrier SIMs VVM may simply be unavailable.

## Steps
1. Find how vmd was stopped (launchd disable / flag), re-enable on a temp basis, watch 5 min.
2. If clean: propose keeping it on. If it loops: cause from oslog.

## Done when
Decision + evidence.

## Result log
- 2026-12-08 17:35 TEL-09/mcp [rsv05c (68A93C14)]: Already resolved on 2026-11-24 (raud14): com.apple.voicemail.vmd was restored into /System/Library/xpc/launchd.plist (sha256 9a22e4d834), connects cleanly to CommCenter (0.19s CPU, 9 MB RSS / 2 MB footprint, 0 Code=4099 errors, idle after init), and is listed as working in devices/redfin/device.conf. Closing per owner.
