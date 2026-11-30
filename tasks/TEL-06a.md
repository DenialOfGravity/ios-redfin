# TEL-06a: Bluetooth during calls: safe refusal + chip recovery

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/TEL-06a` (worktree `~/wt/TEL-06a`) |
| Priority | tier 1 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 4/5 / 2/5 |
| Estimate | 1 agent-days |
| Phone use | heavy |
| Owner needed | One call with BT headphones connected. |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-06b, NET-04 |
| Earlier work | in main (xnu/src): patch 1470 |
| Kernel changes | commits on `task/TEL-06a` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-handover-2026-11-14.md (Root causes: Bluetooth call crash; Open decision 3)
- ctx patches 1305 (BT moved into the kernel)

## Where it stands (2026-11-26; verify on the phone before relying on it)
A call with BT headphones jams the WCN3998 until reboot: no HFP/SCO path exists; host-link call-audio packets fill the chip's buffers. The planned near-term fix was 'btd refuses call-audio links + self-recovery'. btd-bridge is now in the kernel (1305), so the fix belongs in sweet_bt / sweet_btbridge. Unknown if anything was done since.

## Goal
With BT headphones connected, a call stays on the phone (earpiece/speaker) cleanly, media over BT keeps working, and the chip never jams; if it does, the kernel resets it without a reboot.

## Steps
1. Desk: find where SCO/eSCO setup (HCI Setup Synchronous Connection, HFP SLC via RFCOMM is in bluetoothd) reaches the kernel bridge. Refuse sync-connection setup with a proper HCI status so bluetoothd/iOS treats the headset as having no call audio, or hide HFP from the route.
2. Add a jam detector (tx credits stuck N seconds) + controller reset + re-init path in the kernel bridge (sysctl).
3. Owner call with headphones: call audio stays on phone, no jam, headphone media works after the call.

## Done when
Owner call passes; jam recovery tested by forcing it once if possible.

## Out of scope
Real HFP audio (TEL-06b).

## Result log

- 2026-11-30 18:09 migration: the report below moved here from agent/briefs/2026-11-26/results/TEL-06a.md

### Report


- **Outcome**: done — `1470-redfin-tel06a-bt-sco-refuse-recovery.patch` safely refuses host/remote SCO/eSCO setup and adds a zero-poll jam watchdog + WCN3998 live recovery path (`kern.sweet_bt_recover=1`); owner confirmed a live call with BT headphones stays on the phone with zero BT jam and A2DP media resumes normally afterward.

#### Changes
- **Branch / Commit**: `wq/TEL-06a` (local only, off `e152a9a9` / `rpwr02`), commit `f9fbb756`; bundle `PF/agent/stage/tel06a.bundle` (`refs/heads/wq/TEL-06a`).
- **Kernel patch**: `1470` (`xnu/patches/1470-redfin-tel06a-bt-sco-refuse-recovery.patch`) touching `bsd/dev/sweet_bt.c`:
  - Refuses host SCO/eSCO commands (`0x0407`, `0x0428`, `0x0429`, `0x043d`, `0x043e`) locally with `HCI_Command_Status 0x1A` and logs their full payload for `TEL-06b`.
  - Rejects remote SCO/eSCO `EV_CONN_REQ` (`0x04`, link type `0x00`/`0x02`) with `0x042a` (`0x13`) and drops stray `H4_SCO` packets.
  - Adds zero-poll jam watchdog (`bt_wd_thread`) tracking pending HCI commands, inflight ACL TX credits (`EV_NUM_COMPLETED_PKTS`), and `EV_HW_ERROR`, plus live recovery re-running `bt_bringup()` and injecting synthetic `EV_HW_ERROR` to `bluetoothd`.
- **Sysctls & defaults**: `kern.sweet_bt_sco_refuse=1` (RW, default on), `kern.sweet_bt_jam_sec=5` (RW, default 5 s, 0 off), `kern.sweet_bt_recover` (RW trigger, write `1` to force reset/re-init), extended `kern.sweet_bt_stats` (`sco ref`, `drop`, `jam`, `rec`, `acl`, `hwerr`).
- **Phone files**: none (`PF/rtel06a1/redfin-rtel06a1.img` from `builds/xnu/wq_TEL-06a-f9fbb756da`, RAM-booted).

#### Verification
- `pa cycle rtel06a1 agent/stage/tel06a.bundle/wq/TEL-06a`: ok in 91 s (build 17 s, `ISA check ok`, `COMPILER.txt` present, `panic 0`, `kern.uuid 41397F7C-BE86-3462-9DB7-74C80A56E881`).
- **Forced WCN3998 recovery (`sctl kern.sweet_bt_recover 1`)**: re-downloaded `crbtfw32.tlv` (545 ms) + `crnv32.bin` (109 ms) + `HCI_Reset` in ~1.2 s; injected `EV_HW_ERROR` at `116.496 s`; `bluetoothd` reconnected `com.apple.uart.bluetooth` within 270 ms (`116.514 -> 116.766 s`) and completed 61 init commands (`rec=1/0`, `junk=0`).
- **Owner live call with BT headphones**: call audio stayed on phone (speakerphone/loudspeaker switching worked), attempting to select BT headphones in Call UI did not jam WCN3998, and A2DP media over BT worked fine after the call.
  - `sctl kern.sweet_bt_stats`: `ready 1 | host 183819B/868P ctrl 2380P | junk=0 | sco ref=20/0 drop=0/0 | jam=0 rec=1/0 acl=0 hwerr=0`.
  - `pa klog --grep 'SWEET BT: SCO'`: captured 20 `0x0428` (`HCI_Setup_Synchronous_Connection`, 17 B) attempts across 4 retries (`Voice_Setting 0x0063` transparent/mSBC and `0x0060` CVSD, 8000 B/s TX/RX, packet types `0x0380`/`0x03c8`/`0x03c6`).

#### Leftovers on the Phone
- None (`temp_overrides: none`, no temp files).

#### Open Issues, NEEDS GEMINI, OWNER ACTION
- **Open issues**: none for TEL-06a (real HFP SCO call audio is tracked in `TEL-06b`).
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: none.
