# GPU-22: IOSurface release traps: trap 4 detaches, trap 5 releases (lookup race)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/GPU-22` (worktree `~/wt/GPU-22`) |
| Priority | tier 3 of 4 |
| Value / complexity | 2/5 (removes a rare unmapped-surface crash path in multithreaded IOSurface users: backboardd, WebKit, mediaserverd) / 1/5 |
| Phone use | light |
| Owner needed | no |
| Depends on | nothing |
| Related | GPU-16, DSP-12, DSP-14, `docs/learnings/iosurface.md` |
| Kernel changes | commits on `task/GPU-22` in `xnu/src` (`iokit/Kernel/arm/SweetSurface.cpp`) |

## Problem

iOS 16.7's `IOSurface.framework` lets go of a surface in two kernel calls. In `_IOSurfaceClientRelease`
(0x1a39827bc in the 16.7 shared cache):
1. Under `__iosCacheMutex` it drops the client's own count. At zero it removes the id from `__iosCacheDict` and calls
   `IOConnectTrap1(conn, 4, id)` with the mutex still held.
2. It unlocks the mutex and releases the client object.
3. It calls `IOConnectTrap1(conn, 5, id)`.

`SweetSurface.cpp:2582-2583` maps both traps to `trapRelease`: drop the count, and remove and unmap at zero. With the
usual count of 1, trap 4 unmaps and trap 5 finds nothing. The race:
- Thread A's trap 4 unmaps the surface.
- Thread B looks up the same id. The framework's cache no longer has it, `addRef` finds no reference, and it maps the
  surface again with count 1.
- Thread A's trap 5 drops thread B's new mapping. Thread B's `IOSurfaceClient` now points at unmapped pixels and state
  page, and the next access crashes (SIGBUS/SIGSEGV).

The `raced->count++` path in `addRef` (count 2) has the same problem. No matching crash was found in the recent
klogs during the 2026-12-09 scan; this is a latent race, not a reproduced bug.

References:
- hakios-xnu-kernel `drivers/iokit/MiniIOSurface.cpp`: `kSurfaceTrapDetach = 4` marks the reference detached; lookups
  skip detached references and make a fresh view; `kSurfaceTrapRelease = 5` drops the detached reference first.
- pixel3-ios patch 0182 makes trap 5 a no-op instead. That leaks a mapping in the rare failed-lookup case, so prefer
  hakios's way.

## Goal

Trap 4 marks this client's reference detached. Trap 5 drops the detached reference, or the live one if none is
detached. `addRef` and `findRef` ignore detached references. Closing the connection still frees everything.

## Steps

1. Add a `detached` flag to `SweetSurfaceRef`. Trap 4 sets it. Trap 5 drops the detached reference (falling back to
   the live one). Lookups match only non-detached references.
2. Check the existing paths that rely on `findRef`: the in-use waits (1258), `SweetSurfaceCoh`, the GPU import paths.
3. Optional: a small stress program that looks up and releases one surface from two threads in a loop.
4. RAM-boot, smoke test 10 min, quick Safari / Photos / Camera / Control Center use. Surface counts stable (no leak
   across app launches).

## Done when

The traps follow the framework's detach/release protocol, there is no new crash or surface leak, and it is merged.

## Stop and report if

Surface or mapping counts grow without bound, or backboardd crashes in `IOSurfaceClient*`.

## Result log

  `MiniIOSurface.cpp`; pixel3-ios 0182).
- 2026-12-09 19:58 scan/claude [rtr-0014 (CD376B41)]: Folded into GPU-23 as part 1a (same file, same pass): do it there; close this task when GPU-23 merges.
- 2026-12-10 09:06 local [rtr-0045 (5A231973)]: closed: done as GPU-23 part 1a (release traps 4/5, merged to main 5795217f; surf_part1_test 16/16 on rtr-0023).
