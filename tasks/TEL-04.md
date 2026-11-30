# TEL-04: Call audio polish and validation

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/TEL-04` (worktree `~/wt/TEL-04`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 4/5 / 2/5 |
| Estimate | 1-2 agent-days |
| Phone use | heavy (calls) |
| Owner needed | Owner places/answers test calls and reports what they hear. |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-05, TEL-06a, MED-06 |
| Earlier work | in main (xnu/src): patch 1450 |
| Kernel changes | commits on `task/TEL-04` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-handover-2026-11-14.md (sections 2-6)
- claude/redfin-status-2026-11-14b.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Calls: two-way audio via the native pipeline (1090/1095 voice proxy, RedwoodAudio 'Baseband Voice' device, 1092). Open since 11-13/14: keypad tones (DTMF) from the port not heard far-side, mute untested, volume ~20-24 dB under Android, possible 16 kHz vs 8 kHz mismatch (kern.sweet_qmi_vocoder 1 untested), uplink underruns. Status bar showed SOS during calls (TEL-02). Check whether stage-4 sysctls are boot defaults on the current build.

## Goal
DTMF works far-side, mute works, volume matches Android-ish levels, stage-4 settings are kernel defaults.

## Steps
1. Desk: check current defaults (`ctx sysctl voice`, `ctx sysctl vocoder`). DTMF: iOS sends DTMF via CommCenter -> QMI VOICE START_CONT_DTMF/STOP_CONT_DTMF (or in-band). Check our QMI router passes them (klog grep during a call) and whether the modem needs in-band audio tones instead.
2. Prepare A/B switches: vocoder 16k, downlink/uplink proxy gain, amp level. Each a sysctl you can change live during one call.
3. One owner call session (~10 min): DTMF to a phone menu, mute on/off, three gain steps, vocoder 0/1. Record what the owner hears.
4. Make the winners kernel defaults on wq/TEL-04.

## Done when
Owner confirms DTMF + mute + volume on a call; defaults set.

## Stop and report if
Bluetooth in calls (TEL-06a/b).

## Result log

- 2026-11-30 17:47 migration: the report below moved here from agent/briefs/2026-11-26/results/TEL-04.md

### Report


- **Outcome**: done — Stage-4 native call audio (`kern.sweet_voice_proxy=2`), Call UI Mute, far-side in-band Q.23 DTMF, earpiece/speaker switching, and volume levels all passed owner live-call validation and are now kernel defaults on `wq/TEL-04`.

#### Changes
- **Branch / Commits**: `wq/TEL-04` (`d2af534e` -> `bd429016` -> `4ed09126`); bundle `PF/agent/stage/tel04.bundle` (`refs/heads/wq/TEL-04` at `4ed09126`).
  - `d2af534e`: Stage-4 defaults (`voice_opts`, `voice_auto`, `qmi_vocoder`, `gain_rx`, `gain_tx`), `kern.sweet_voice_mute`, and Q.23 in-band uplink DTMF (`kern.sweet_voice_proxy_dtmf`).
  - `bd429016`: Wire `kern.sweet_voice_mute` to CVS `VSS_IVOLUME_CMD_MUTE_V2` on direct path as well as proxy path.
  - `4ed09126`: Default `kern.sweet_voice_proxy=2` (Stage-4 `/dev/redwood-voice`) and apply `kern.sweet_voice_proxy_gain_dl` in mode 2 `dl_frame()`.
- **Kernel patch**: `1450` (`xnu/patches/1450-redfin-tel04-call-audio.patch`) touching `bsd/dev/sweet_voice.c`, `bsd/dev/sweet_qmux.c`, and `bsd/dev/sweet_vproxy.c`.
- **Sysctls & boot defaults**: `kern.sweet_voice_proxy=2`, `kern.sweet_voice_proxy_pace=1`, `kern.sweet_voice_proxy_dtmf=1`, `kern.sweet_voice_opts=1920` (`0x780`), `kern.sweet_voice_auto=1`, `kern.sweet_qmi_vocoder=1`, `kern.sweet_voice_gain_rx=6` (+6 dB), `kern.sweet_voice_gain_tx=4` (+4 dB), `kern.sweet_voice_mute=0` (live RW), `kern.sweet_voice_proxy_gain_dl=0` (live RW), `kern.sweet_voice_proxy_gain_ul=0` (live RW).
- **Phone files**: none (`PF/rtel04e/redfin-rtel04e.img` from `builds/xnu/wq_TEL-04-4ed09126a1`, RAM-booted).
- **Flags**: relies on existing `/var/local/redwood-call-route=4` (unchanged).

#### Verification
- **Live 82 s mode-2 call on `rtel04d` (`bd429016`, `FCB8760D-A692-30D6-96EC-AE3A7B7B0411`) with `sctl kern.sweet_voice_proxy 2`** (`382.331..464.602 s`): owner confirmed all checks passed (two-way earpiece audio, earpiece <-> speaker route switches, Call UI Mute on/off, far-side DTMF `'1'`, `'2'`, `'3'`, volume).
  - `sctl kern.sweet_voice_proxy_stats`: `PACED dl 8198 periods (fail 0 lost 0 busy 0, gap min/avg/max 8782/10000/11282 us) ul 8198 periods (fail 0 busy 0) late 0 | dl dup 0 zero 1301 peak 32768 ul peak 32768 | dsp queued 30 ms | under dl 0 ul 0, over dl 0 ul 0, trim 0, slips dl +0 ul +0`.
  - `pa klog --grep 'SWEET VOICE|DTMF'`: `SWEET VOICE DEV: call down: dl 8198 frames (25 unread, 0 samples dropped), ul 8198 frames (2432 underrun samples, 0 dropped)` (~152 ms UL underrun across two ~66 ms route-switch reopens); QMI VOICE `0x0029 START`/`0x002a STOP` for `'1'`, `'2'`, `'3'` (`error 0x0`); 5 RX DTMF events (`+1..+31 ms` proxy latency); sound feeder `8523` periods, `0` underflows; clean AFE `0x2000`/`0x2001` teardown.
- **Final default build `rtel04e` (`4ed09126`, `builds/xnu/wq_TEL-04-4ed09126a1`)**: build 18 s, `ISA check ok`, `COMPILER.txt` present; after `fastboot set_active a` (`slot-unbootable:a: no`, `slot-retry-count:a: 3`) + `pa boot rtel04e`, booted to `kern.uuid FCBE97FA-4F3C-38EF-B648-A3B40A1811B1`, `pa klog` `panic 0`.
- **Boot defaults on `rtel04e` (`sctl`)**: confirmed `kern.sweet_voice_proxy=2`, `kern.sweet_voice_proxy_pace=1`, `kern.sweet_voice_proxy_dtmf=1`, `kern.sweet_voice_opts=1920`, `kern.sweet_voice_auto=1`, `kern.sweet_qmi_vocoder=1`, `kern.sweet_voice_gain_rx=6`, `kern.sweet_voice_gain_tx=4`, `kern.sweet_voice_mute=0`, `kern.sweet_voice_proxy_gain_dl=0` (live toggle `0 -> 3 -> 0` verified), `kern.sweet_voice_proxy_gain_ul=0`.

#### Leftovers on the Phone
- None (`temp_overrides: none`; all live toggles restored; no temp files left).

#### Open Issues, NEEDS GEMINI, OWNER ACTION
- **Open issues**: none for TEL-04 (note: mode 2 expects `/var/local/redwood-call-route=4` so `mediaserverd` opens `/dev/redwood-voice`; fallback to `kern.sweet_voice_proxy=0` remains available live if needed).
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: none.
