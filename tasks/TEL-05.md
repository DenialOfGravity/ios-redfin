# TEL-05: Proximity: on during calls, off otherwise

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/TEL-05` (worktree `~/wt/TEL-05`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 3/5 / 3/5 |
| Estimate | 1-2 agent-days |
| Phone use | heavy (calls) |
| Owner needed | One test call. |
| Depends on | nothing |
| Overlaps (coordinate) | TEL-04, SEN-01 (same ADSP sensor bridge) |
| Kernel changes | commits on `task/TEL-05` in `xnu/src` (no patch numbers any more); old reserved range 1460-1469 |

## Read
- claude/redfin-inventory-2026-11-16.md (Proximity)
- ctx patches 1306 (kernel sensor bridge)

## Where it stands (2026-11-26; verify on the phone before relying on it)
Proximity stays on permanently (the under-display sensor flashed when cycled; full-time mode once crash-looped backboardd). Sensors moved into the kernel (1306, sweet_sensors). 1304 quiesces non-prox ADSP sensors while asleep. Wanted: on during a call (screen off at the ear), off otherwise, like an iPhone.

## Goal
iOS's own proximity requests (backboardd/SpringBoard enabling it for a call or Raise-to-speak) switch the sensor on and off through our kernel bridge; screen blanks at the ear during a call; no flashing; no idle cost.

## Steps
1. Find how iOS asks for proximity on the iPhone X (AppleSPU/HID usage + 'proximity-mode' properties; backboardd BKSHIDProximity) and what our bridge exposes now (`ctx find` in sweet_sensors.c / SweetHID).
2. Make the bridge honour enable/disable from iOS instead of always on; keep a sysctl to force 'always on' (current behaviour).
3. Check the flashing: when cycled, keep the sensor's LED/drive config the same as stock (look at stock behaviour in the stock ADSP registry under PF/Stock if needed).
4. Owner test call: hand over the sensor, screen goes off/on; after the call, sensor off (`kern.sweet_sensors_stats`).

## Done when
Sensor on only during calls, screen blanks at the ear, no flashing.

## Out of scope
Auto-brightness (SEN-01).

## Result log
