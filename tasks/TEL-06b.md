# TEL-06b: Bluetooth HFP call audio

| | |
|---|---|
| State | done |
| Owner | TEL-06b/gemini |
| Branch | `task/TEL-06b` (worktree `~/wt/TEL-06b`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 3/5 / 5/5 |
| Estimate | 7-10 agent-days |
| Phone use | heavy |
| Owner needed | Several calls with a BT headset. |
| Depends on | TEL-06a |
| Overlaps (coordinate) | TEL-04 |
| Kernel changes | commits on `task/TEL-06b` in `xnu/src` |

## Read
- claude/redfin-handover-2026-11-14.md
- claude/redfin-metal-plan-and-inventory-2026-11-14.md (Bluetooth in calls: 'Yofuness has HFP working')

## Where it stands (2026-11-26; verify on the phone before relying on it)
No SCO path. On the Pixel 5 the WCN3998 routes SCO audio to its own audio interface (slimbus/PCM to the WCD/ADSP), not over the host UART. Yofuness's sunfish port reportedly has HFP working: study it first.

## Goal
Call audio through a BT headset, selectable from the iOS call audio route menu.

## Steps
1. Research (1 day, report before coding): Yofuness ios-flame sunfish branch HFP implementation; how the chip is told to route SCO over HCI (vendor command) vs PCM; which side does mSBC/CVSD.
2. Pick: (a) SCO over HCI into the kernel, then into the 'Baseband Voice' proxy pipeline, or (b) PCM path through the ADSP (AFE port for BT SCO + CVP device change).
3. Implement behind kern.sweet_bt_sco (risky: SCO jams the chip); iOS must see the headset route as call-capable only when it is on. Default it on once the owner's headset calls pass.

## Done when
Owner call over a BT headset both ways.

## Stop and report if
If research shows only path (b) and it needs ADSP topology we don't have, stop after the research report.

## Result log

- 2026-11-30 00:00 migration: state paused: paused by the owner on 2026-11-30 until the cleanup is done. Done so far: patch 1480 (HFP SCO over HCI via 0x043d/0x043e Data_Path=0, behind kern.sweet_bt_sco) is in main. Next: fix the SCO recovery loop it triggers, then test 0x043d Data_Path=0; if the WCN3998 cannot sustain SCO over HCI, keep kern.sweet_bt_sco=0 and record why here
- 2026-12-14 15:45 TEL-06b/gemini [rkmv09c (7A281597)]: Learnings read: audio L1-L4, tooling L1-L9 (no BT topic yet). Audited patch 1480 in sweet_bt.c: found recovery-loop root causes (unflushed stale H4 TX bytes across recovery in bt_tx_thread + missing SCO-over-HCI jam/HW_ERROR circuit breaker) and inspected crnv32.bin NVM tags (tag 44/80 PCM/SLIMBUS). Implementing BT-stack fixes in sweet_bt.c while keeping kern.sweet_bt_sco=0 default safe.
- 2026-12-14 16:10 TEL-06b/gemini [rbt01 (0F80C3FC)]: merged: task/TEL-06b (23cc203e) into main (478151d5) [BT-stack part]; verified on rbt01 (623 s smoke, panic 0, 0 new crashes). Fixed BT recovery H4 framing (recover_gen stale-TX drop + wait_host_reset guard until HCI_Reset), added SCO-over-HCI jam/HW_ERROR circuit breaker (auto-disarms kern.sweet_bt_sco -> TEL-06a 0x1a refusal to prevent recovery loops), added SCO handle tracking & EV_NUM_COMPLETED_PKTS isolation, and dropped btd-bridge.pid write. Forced WCN3998 recovery over Skywalk passed cleanly (rec=1/0, junk=0, h=0 trip=0 err=0). kern.sweet_bt_sco remains 0 (default safe); task stays paused pending owner live BT headset call test (and audio-side routing if needed).
- 2026-12-14 17:23 local [rbt04 (91F49AC5)]: Learnings read: audio L1-L4, bluetooth L1-L2, cellular L3-L5. Verified iOS 16 BTAudioHALPlugin defaults HFPAudioDevice to 'shci' (SCO over HCI via BTAudioSkywalk <-> bluetoothd HFPSendThread <-> H4_SCO) and VirtualAudio bridges Baseband Voice (SweetAudio2) <-> BluetoothHFP. About to run a bounded 4s AVAudioSession PlayAndRecord+AllowBluetooth HFP eSCO probe with kern.sweet_bt_sco=1 (circuit breaker armed, reverting to 0 immediately after).
- 2026-12-14 17:50 TEL-06b/gemini [rbt06 (87AE8BD9)]: rbt06 (d6c2129a) booted verified: added integer-only sweet_msbc.h (65.5-66.1 dB SNR vs libsbc), RX-clocked SCO TX pacing for mSBC+CVSD in sweet_bt.c, and fixed recovery abort_rx deadlock in sweet_geniuart.c (sweet_bt_recover=1 verified 1.0s clean recovery). Waiting on headset reconnect for live HFP probe.
- 2026-12-14 17:52 TEL-06b/gemini [rbt06 (87AE8BD9)]: rbt06 live 4s HFP mSBC probe PASSED on Nothing Ear: sr=16000 peak=-10.9dB, tx=497/605 rx=497 dec=451 bad=4 uf=29 of=0 trip=0 jam=0 hwerr=0, clean eSCO teardown (h=0). Enabling kern.sweet_bt_sco=1 for owner live call test.
- 2026-12-14 18:09 TEL-06b/gemini [rbt07 (4BA9445C)]: merged: task/TEL-06b (fdbbb7e8) into main (082d6a75); verified on rbt07 (643 s smoke, 0 panics, 0 jams, kern.sweet_bt_sco=1 default) and owner live calls on rbt06 (tx=6824 rx=6824 dec=6730 bad=5 of=0 jam=0, seamless route switch + post-call media resume).
