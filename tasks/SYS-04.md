# SYS-04: Siri: re-test on the native Metal path

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-04` (worktree `~/wt/SYS-04`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 2/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | nothing |
| Kernel changes | commits on `task/SYS-04` in `xnu/src` |

## Read
- claude/redfin-later-list.md (Siri entry)

## Where it stands (2026-11-26; verify on the phone before relying on it)
11-09: holding power for Siri crashed SpringBoard (unrecognized selector in -[SUICOrbView _drawSiriFrame:]) on SweetMetal2. SpringBoard now runs on HakiosMetal ('metal: all on hm'). Not re-tested since.

## Goal
Know whether Siri works now; if not, the exact failing call and which layer owns it.

## Steps
1. Hold the side button (`pa key` long press; check `pa help key`) on the current default; watch CRASH lines and SpringBoard/assistantd oslog.
2. If a Metal/MPS method is missing or a draw is refused: collect the selector/pipeline and fix it in HakiosMetal (or record it here if it is large).
3. If it fails elsewhere (audio input route, network, assistantd entitlements), dig one level and report.
4. Siri needs network: check Wi-Fi is up first.

## Done when
Siri UI opens and listens without a crash, or a clear owner-of-the-fix with evidence.

## Stop and report if
Any HakiosMetal change.

## Out of scope
Apple account / server-side Siri activation issues: report only.

## Result log
- 2026-12-08 17:36 SYS-04/mcp [rsv05c (68A93C14)]: Owner update (new regression): Siri previously launched on HakiosMetal without crashing (though it could not connect), but now does not launch when holding down the power button. Failing to launch also seems to freeze up the volume and power buttons — investigate SpringBoard/backboardd/HID button-state lockup in addition to Siri launch.
- 2026-12-09 08:47 SYS-04/gemini [rsv05c (68A93C14)]: done (no HakiosMetal or kernel bug; clear root cause & owner): (1) HakiosMetal/SUICOrbView crash from 11-09 is gone — com.apple.siri launches and renders SiriHostedScene cleanly on HakiosMetal with 0 SpringBoard/Siri/Metal crashes. (2) Regression root cause (owned by appleid-construct / STR-07/STR-10, out-of-scope Apple Account DB): assistantd crash-loops with SIGABRT in -[ACAccount setEnabled:forDataclass:] ('You can't enable dataclasses on child accounts') because Accounts3.sqlite ZACCOUNT PK=26 (com.apple.account.AppleAccount, owningBundleID='appleid-construct') has ZPARENTACCOUNT=22 (idms) instead of NULL; launchd backs off assistantd to 1280 s, so assistantd is dead when Siri activates (first power-hold leaves an empty SBAssistantWindow stuck in SASRequestStateActive; second hold launches com.apple.siri which times out on areSiriUODAssetsAvailable). (3) Button lockup check: no HID/backboardd/SpringBoard lockup on 1.5 s or 3.5 s power holds — vol+/vol-/power all deliver and update volume/dismiss immediately; the apparent power-button stall is the invisible SBAssistantWindow consuming the next short power press to pop back to SBHomeScreenWindow.
- 2026-12-10 01:49 SYS-04/claude [rtr-0023 (4D4FF9BA)]: assistantd crash loop fixed (rtr-0023): private/store/phone/appleid/appleid-construct.m now keeps the type-20 com.apple.account.AppleAccount top-level (no IDMS parent, as on an iPhone) and re-wires an existing parented row (convergence check includes parent). Installed with pa put (sha 0abf7d98929b68bd, /var/local/appleid-construct is in PF/state/local-ignore.txt); one APPLEID_VERBOSE run: parent=1 -> re-wired, then parent=0 auth=1 "already ok". Before: CRASH assistantd sig 6 every ~10 s (420 this boot); after the fix (uptime ~2230 s): assistantd exec at 2385 s, 0 crashes in 700+ s. Owner check still open: hold the side button for Siri.
