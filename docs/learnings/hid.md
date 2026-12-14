# Learnings: hid

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn hid --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-14 16:04 · NET-07/gemini · rbt01 (0F80C3FC) · observed
iOS 16.7 IOHIDUserDevice ABI (verified from DSC IOKit.framework): matches IOHIDResource, selector 0 passes options + IOCFSerialize dict then calls IOConnectGetService (so IOHIDResourceUserClient::getService must return the created IOHIDUserDevice), selector 2 handles sync+async reports (call sendAsyncResult64 when asyncWakePort != MACH_PORT_NULL), selector 3 completes GetReport/SetReport with 24-byte packed IOSharedDataQueue header (direction, type, (reportID<<8)|flags, length, u64 token). GameController.framework + gamecontrollerd automatically match IOHIDUserDevice inheriting IOHIDEventService when Built-In=false and extendedGameControllerEvent is dispatched.
Evidence: NET-07 rbt01: backboardd opened Keyboard/Mouse/Gamepad IOHIDUserDevices in 3-10ms; gamecontrollerd + GCController.controllers connected Xbox Wireless Controller (extended=1) and delivered live A=1.00, dpadUp=1.00, lstick=(1.00,1.00) events.
