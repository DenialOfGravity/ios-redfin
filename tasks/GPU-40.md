# GPU-40: Fix Texture::purgeDecodedCopies gIdLock re-entrant self-deadlock

| | |
|---|---|
| State | done |
| Owner | |
| Branch | `task/GPU-40` (worktree `~/wt/GPU-40`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (eliminates permanent backboardd freeze caused by re-entrant `gIdLock` self-deadlock when `~Texture()` fires inside `Texture::purgeDecodedCopies()`) / 1/5 |
| Phone use | light (install rebuilt `HakiosMetal.bundle` on verified `rtr-0069`, `mosaic.sh` + wake/smoke check) |
| Owner needed | no |
| Depends on | `GPU-39` |
| Related | `GPU-16`, `GPU-38`, `GPU-39` |
| Learnings | `hmetal`, `gpu` |
| Visual check | no (no rendering/drawing change; concurrency deadlock fix only) |
| Kernel changes | no |

## Goal

Fix the pre-existing `GPU-16` (`1358d841`) self-deadlock in `Texture::purgeDecodedCopies()` (`phone/hmetal/upstream/src/texture_codecs.cpp:911-919`), where destroying a temporary `std::shared_ptr<Texture>` from `kv.second.lock()` inside `std::lock_guard<std::mutex> g(gIdLock)` invokes `Texture::adopt()`'s custom deleter (`texture.cpp:585`) which re-locks non-recursive `gIdLock` on the same thread (observed live in `backboardd[689]` `SMP` dump on `rtr-0069` at `t=1453.9s`). Defer non-matching `shared_ptr<Texture>` destruction until after `gIdLock` unlocks (matching `command.cpp:604`), harden `Texture::adopt()` / `xrTarget()` / `xrLive()` against holding locks across `shared_ptr` destruction, add a multithreaded host regression test in `texture_test.cpp`, rebuild/verify/install `hmetal-mesa`, and merge locally into `main`.

## Checkpoints

## Result log
- 2026-12-14 02:15 GPU-40/rorya [rtr-0069 (7C0977B9)]: starting
- 2026-12-14 02:23 GPU-40/rorya [rtr-0069 (7C0977B9)]: merged: task/GPU-40 (9539bf68) into main (72f6214f), not pushed. Fixed pre-existing GPU-16 (1358d841) re-entrant gIdLock self-deadlock in Texture::purgeDecodedCopies() (defer non-matching shared_ptr<Texture> drops until after gIdLock unlocks), hardened Texture::adopt()/xrTarget()/xrLive() lock scopes, added multithreaded stress regression test. Verified: hmetal-mesa 7188cec479 (444/444 Mesa a620 + 18/18 transport + 222/222 e2e), installed on verified rtr-0069, backboardd restarted + awake with frames moving, hmbench sanity pass, 0 GPU faults/crashes.
