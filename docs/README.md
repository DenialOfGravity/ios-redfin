# docs

Current docs (change them in the same merge as the behaviour they describe):

| Doc | What |
|---|---|
| [devices/redfin.md](devices/redfin.md) | What works, per subsystem (generated from `devices/redfin/device.conf`) |
| [boot.md](boot.md) | How the phone boots, images, the boot slot, recovery |
| [build-and-test.md](build-and-test.md) | Building, installing on the phone, smoke tests, benchmarks |
| [tools.md](tools.md) | Every tool (generated from the tools' own help) |
| [redfin/sweetmon-guide.md](redfin/sweetmon-guide.md), [redfin/sweetmon.md](redfin/sweetmon.md) | Live monitoring and traces |
| [redfin/gpu-perf-guide.md](redfin/gpu-perf-guide.md) | GPU/Metal profiling & iteration handbook (`ir3sweep`, `mosaic.sh`, `perfrun.sh`, `tprobe`, `tsample`, `fpsbench`) |
| [redfin/disabled-services.md](redfin/disabled-services.md) | iOS services switched off on the phone, and why |
| [learnings/](learnings/) | Hints from earlier sessions (`pa learnings`; check the evidence) |
| [from-claude-project/](from-claude-project/) | Staging folder for docs the owner moves over from the old claude.ai Project |

The rules are in [../AGENTS.md](../AGENTS.md), the work in [../tasks/](../tasks/).

[history/](history/) holds retired docs, unchanged: the Pixel 4 and sunfish logs (`HANDOFF.md`, `NOTES.md`,
`sunfish/`), ios-sweet's notes, the early redfin plans (`redfin/`), old status files and the retired tool notes.
Read them for background, never as the current state.
