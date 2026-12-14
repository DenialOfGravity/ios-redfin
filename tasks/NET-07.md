# NET-07: Bluetooth HID devices: keyboards, mice and game controllers through IOHIDResource

| | |
|---|---|
| State | done |
| Owner | NET-07/gemini |
| Branch | `task/NET-07` (worktree `~/wt/NET-07`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (Bluetooth keyboards, mice and game controllers usable in iOS) / 3/5 |
| Phone use | light |
| Owner needed | Owner pairs a Bluetooth keyboard and, if available, a game controller. |
| Depends on | NET-04 (helps: Bluetooth on the kernel bridge validated) |
| Related | NET-04, NET-06 |
| Kernel changes | commits on `task/NET-07` in `xnu/src` (`iokit/Kernel/arm/hid/`) |

## Problem

For a paired HID device, bluetoothd creates an `IOHIDUserDevice` through IOHIDFamily's `IOHIDResource` service and
feeds it the device's report descriptor and reports. Our kernel has no `IOHIDResource` (none in `iokit/` or `bsd/`),
so Bluetooth keyboards, mice and game controllers can at best pair and send no input. To confirm first: pair a
keyboard and watch bluetoothd's oslog for the `IOHIDUserDevice` creation failing.

What we already have: `iokit/Kernel/arm/hid/` builds IOHIDFamily-1915.140.3's `IOHIDEventService`, its queue and user
client unchanged, and backboardd matches them natively (touch and buttons go that way through `SweetHID.cpp`).

Reference: hakios-xnu-kernel `e069a56c` (WCN6750 Bluetooth, "keyboards and game controllers pair") with
`MiniIOHIDResource.cpp` and `board/hid.c`. They hand the reports to backboardd by injecting into it, which this repo's
rules forbid. Here the reports have to become real IOHID services that backboardd and GameController.framework find
on their own.

## Goal

An `IOHIDResource` and `IOHIDUserDevice` in the kernel that accept bluetoothd's device (descriptor, reports,
get/set report) and publish it so keyboard, pointer and gamepad input reaches iOS with no change to Apple's binaries.

## Steps

1. Reproduce: pair a keyboard, capture bluetoothd oslog and klog, and note which service or user-client call fails.
2. Read IOHIDFamily-1915.140.3's open-source `IOHIDResource`, `IOHIDResourceUserClient` and `IOHIDUserDevice`; build
   them unchanged where possible, as was done for the event service.
3. Make the user device visible to backboardd: either IOHIDFamily's own device/interface path to an event service, or
   a small translation into `IOHIDEventService` events (keyboard, pointer, gamepad usages).
4. Test: typing in Notes, the pointer in Safari, a controller in GameController.framework (a game or a test app).

## Done when

A Bluetooth keyboard types in Notes and a controller is seen by GameController.framework, with no new crashes; merged.

## Stop and report if

It turns out to need a change to bluetoothd, backboardd or any other Apple binary.

## Result log
- 2026-12-14 15:45 NET-07/gemini [rkmv09c (7A281597)]: Learnings read: tooling L1-L9 (no HID topic yet). Verified iOS 16.7 IOKit IOHIDUserDevice ABI from DSC (IOHIDResource service, selectors 0/1/2/3/5, IOConnectGetService, 24B IOSharedDataQueue header, _GCControllerManagerServer HIDEventSystemClient matching). Implementing IOHIDResource/IOHIDResourceUserClient/IOHIDUserDevice + HID descriptor parser in xnu/src/iokit/Kernel/arm/hid/.
- 2026-12-14 16:10 NET-07/gemini [rbt01 (0F80C3FC)]: merged: task/NET-07 (bf85f978) into main (0f4eae4c); verified on rbt01 (623 s smoke, panic 0, 0 new crashes). In-kernel IOHIDResource + IOHIDResourceUserClient + IOHIDUserDevice with HID 1.11 descriptor parser: backboardd auto-opened virtual BT Keyboard, Mouse and Gamepad in 3-10 ms (req=1/0 LED SetReport queued); gamecontrollerd + GameController.framework connected Xbox Wireless Controller (extended=1) and delivered live A=1.00, dpadUp=1.00, lstick=(1.00,1.00) events (created=6 active=0 reports=12 kbd=2 ptr=3 scroll=1 gc=7); docs/learnings/hid.md updated. Owner optional confirmation: pair physical BT keyboard/controller.
- 2026-12-14 17:17 local [rbt04 (91F49AC5)]: Owner confirmed physical Bluetooth keyboard works end-to-end on rbt04 (kern.sweet_hid_resource_stats: created=1 reports=194 kbd=166 req=1/0).
