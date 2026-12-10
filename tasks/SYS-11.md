# SYS-11: Build the kernel with __ARM_ARCH_8_2__ (LSE os_atomic, CASA ticket lock, UAO)

| | |
|---|---|
| State | done |
| Owner | SYS-11/pi |
| Branch | `task/SYS-11` (worktree `~/wt/SYS-11`) |
| Priority | tier 3 of 4 |
| Value / complexity | 2/5 (XNU's own atomics on LSE instead of LL/SC on 8 cores; starvation-free read-modify-write) / 1/5 |
| Phone use | light (one boot, smoke test, fpsbench A/B) |
| Owner needed | no |
| Depends on | nothing |
| Related | GPU-01 (UI pacing), `tools/agent/localbuild/xnu.sh` |
| Kernel changes | commits on `task/SYS-11` in `xnu/src` (`makedefs/MakeInc.def`) |

## Problem

XNU keys its ARMv8.2 code on `__ARM_ARCH_8_2__`, a macro that Apple's clang defines and upstream clang does not.
Our local toolchain (clang 24.0.0git, `-mcpu=cortex-a55+crypto`) defines `__ARM_ARCH 8`,
`__ARM_FEATURE_ATOMICS 1` and the FP16 feature macros, but not `__ARM_ARCH_8_2__`. The kernels on the phone come from
these local builds. What that turns off:

- `libkern/os/atomic_private.h:182`: `OS_ATOMIC_USE_LLSC` stays 1, so `os_atomic_rmw_loop` uses LDXR/STXR loops and
  `OS_ATOMIC_HAS_STARVATION_FREE_RMW` is 0. In the built kernel (`DEVELOPMENT_ARM64_SWEET`, 2026-12-06) the compiler
  already emits LSE where it chooses (159 CAS, 856 LD<op>, 148 SWP), next to 272 LDXR / 212 STXR from those loops.
- `osfmk/arm64/machine_routines_asm.s:759`: the ticket lock takes LDAXR/STXR instead of CASA.
- `osfmk/arm64/cswitch.s:77/139`: UAO is not saved or restored on context switch. This is harmless while nothing sets
  UAO; the define turns both on together.
- Not affected: FP16 reporting (`hw.optional.neon_fp16`, commpage `kHasFeatFP16` come from ID_AA64PFR0_EL1).

hakios-xnu-kernel `17101b57` builds with `-D__ARM_ARCH_8_2__=1` for the same reason (their CPUs are A55 + A78).

## Goal

Kernels built with `__ARM_ARCH_8_2__` defined, verified on the phone, with no regression.

## Steps

1. Add `-D__ARM_ARCH_8_2__=1` to `MACHINE_FLAGS_ARM64_SWEET` (`makedefs/MakeInc.def:67`). `grep -rn __ARM_ARCH_8_2__`
   the tree for anything else it switches on and check each one is valid on A55/A76 (all are ARMv8.2-A with LSE, UAO
   and FP16).
2. Build. Count exclusive pairs versus LSE in the kernel's executable sections: LDXR/STXR should drop to the
   hand-written assembly only.
3. RAM-boot, `verified`, smoke test 10 min, `fpsbench` v4 A/B against main.

## Done when

The kernel boots `verified` with the define, LL/SC loops are gone from `os_atomic`, the smoke test passes, fpsbench shows
no regression, and it is merged.

## Stop and report if

An undefined-instruction panic early in boot (UAO or CASA on a core), or any new panic.

## Result log

  `clang -dM -E -mcpu=cortex-a55+crypto`; atomics counted in the built kernel's `__TEXT_EXEC`).
- 2026-12-10 02:21 SYS-11/pi [rtr-0025 (6606E940)]: starting: auditing __ARM_ARCH_8_2__ across xnu/src and adding -D__ARM_ARCH_8_2__=1 to MACHINE_FLAGS_ARM64_SWEET
- 2026-12-10 02:29 SYS-11/pi [rtr-0025 (6606E940)]: built task/SYS-11 (92bd47f1 + d74bf870): added -D__ARM_ARCH_8_2__=1 to MACHINE_FLAGS_ARM64_SWEET and fixed xnu-clang-ccache to bypass ccache for .s/.S. Verified disassembly vs baseline: stxr 229->36, ldxr 243->119, cas 174->326 (incl. casa in _hw_lck_ticket_reserve_orig_allow_invalid), uao 0->6 (cswitch.s), ISA check ok. Next: RAM-boot, 10-min smoke, fpsbench A/B vs main.
- 2026-12-10 03:37 SYS-11/pi [rtr-0032 (520356F9)]: merged: task/SYS-11 (92bd47f1, d74bf870) into main. Changes: added -D__ARM_ARCH_8_2__=1 to MACHINE_FLAGS_ARM64_SWEET (xnu/src/makedefs/MakeInc.def) and fixed tools/agent/localbuild/bin/xnu-clang-ccache to bypass ccache for .s/.S (Darwin clang preprocesses lowercase .s). Disassembly verified on rtr-0031 vs baseline: stxr 229->36 (-84%), ldxr 243->119, cas 174->326 (+152 incl. casa in _hw_lck_ticket_reserve_orig_allow_invalid), uao 0->6 (cswitch.s), ISA check ok. Verified isolated on rtr-0031 (kern.uuid 7872CB4D): booted verified, 650.9 s (>10 min) clean smoke (0 panics, 0 new crashes, Wi-Fi state 5, cellular up, display/touch OK). fpsbench v4 A/B (3 runs each, cold-boot signal-bar state, 0 dropped): main-v4 vs sys11-v4 — no regression, net wins on CC (78.6%->82.2% on-time, stalls 33->15, p99 88.9->44.4 ms), close/close2 (0 hitches/stalls, 95.8%/96.3%), open2 (53.6%->56.3%); settings 98.0% vs 97.5% (p95 11.1 ms). Left on phone: none.
