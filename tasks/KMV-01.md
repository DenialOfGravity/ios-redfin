# KMV-01: Move venusd into a kernel video driver

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/KMV-01` (worktree `~/wt/KMV-01`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Userland -> kernel |
| Value / complexity | 4/5 / 4/5 |
| Estimate | 5-7 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | MED-01, MED-03 |
| Kernel changes | commits on `task/KMV-01` in `xnu/src` (no patch numbers any more); old reserved range 1650-1659 |

## Read
- claude/redfin-status-2026-11-21-venus-baseline.md
- PF/logs/research/venus-robust-2026-11-20.md and venus-hw-video-2026-11-20.md (on disk; targeted)

## Where it stands (2026-11-26; verify on the phone before relying on it)
venusd (userland, launchd job org.iosonpixel.venusd) owns the Venus firmware: loads it once per boot, runs HFI sessions, power collapse, watchdog; the VideoToolbox plug-ins (vtvenc.dylib in mediaserverd, vtvenus.dylib for decode) talk to it over a socket. Must not be SIGKILLed while it holds Venus. On a real iPhone the codec engines are kernel drivers (AppleAVE2 / AppleAVD) with an IOUserClient, and the VT plug-ins talk to the kernel directly.

## Goal
A kernel Venus driver (IOKit service + user client) owns firmware, HFI queues, sessions, power and recovery; the VT plug-ins open the user client instead of the socket; venusd retired (exits early under a sysctl, like sensd/wland).

## Steps
1. Map venusd's responsibilities (ctx outline on venusd sources at its `ctx running` ref): firmware load, HFI cmd/msg queues, session table, buffer registration with /dev/vmmu, power collapse timer, error recovery.
2. Design the user-client API close to what the plug-ins already send (keep the plug-ins' change small). Write it in the result before coding.
3. Move in stages behind kern.sweet_venus_kernel: firmware + sys init, then encode sessions, then decode, then power collapse.
4. Check: vtenc_test 1080p H.264 90/90 frames at bitrate, Camera 1080p30 recording, decode test clip, power collapse 1.5 s after last session.

## Done when
All checks pass with venusd absent; kill-safety problem gone (a crashing client can't wedge the hardware).

## Result log
