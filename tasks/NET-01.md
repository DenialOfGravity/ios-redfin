# NET-01: NFC: tag reading and long writes

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/NET-01` (worktree `~/wt/NET-01`) |
| Priority | tier 3 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 2/5 / 2/5 |
| Estimate | 1-2 agent-days |
| Phone use | light |
| Owner needed | Owner taps an NFC tag (needs one). |
| Depends on | nothing |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/NET-01` in `xnu/src` (no patch numbers any more); old reserved range 1550-1559 |

## Read
- claude/redfin-status-2026-11-17-nfc.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
nfcd reaches 'Hardware available' at boot; reader mode on by default (1155); the ST54J powers only during an RF session. Never tested with a tag. Known limit: sweet_se7_xfer writes at most 8 bytes; longer APDUs need NCI segmentation or a FIFO-refill write in sweet_mic.c.

## Goal
A CoreNFC reader session reads an NDEF tag; long writes work; chip powers down after.

## Steps
1. Desk now: implement the FIFO-refill write in sweet_mic.c behind a sysctl (the proper fix for >8-byte writes).
2. Prepare the test (klog greps in the status doc). Put the tag test under OWNER ACTION.
3. After the owner's tap: if nfcd rejects the activation (NCI 2.0 format), add the fwif 0x800000 NFC-A 2.0->1.0 translation.
4. Check `kern.sweet_nfc_rdr` shows on=0 thread=0 after the session.

## Done when
Tag read in an app + chip off after.

## Out of scope
Apple Pay / card emulation (out of scope).

## Result log
