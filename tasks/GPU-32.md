# GPU-32: HakiosMetal: fix HM_SPEC_ASYNC=1 (async specialisation waits 5 s on the render thread and never compiles)

| | |
|---|---|
| State | done |
| Owner | GPU-32/antigravity |
| Branch | `task/GPU-32` (worktree `~/wt/GPU-32`) |
| Priority | tier 3 of 4 |
| Value / complexity | 2/5 (with a warm stage cache the synchronous path costs 1-2 ms per configuration; the win is cold-cache freezes) / 2/5 |
| Phone use | light (one backboardd A/B with a cold specialisation cache, visual check of CC long-press) |
| Owner needed | no |
| Depends on | nothing |
| Related | GPU-28, GPU-29, GPU-30 |
| Learnings | `hmetal`, `gpu` |
| Visual check | yes (a missing layer while an async compile runs) |
| Kernel changes | none (`phone/hmetal/bench/plugin.py`, HakiosMetal plug-in build) |

## Problem

`HM_SPEC_ASYNC=1` (opt-in, `phone/hmetal/bench/plugin.py`, the `HM_SPEC_ASYNC` edit of `hakiosProgramFor:` near
line 2332) is meant to compile a new configuration of a program that must not draw unspecialised (`hm_v7_wait`:
`HM_DENY`, `HM_HANG_BLAME`, `HM_SPEC=2`) on the specialiser's queue and leave its draws out until it lands. Instead the
async branch sets `mine = NO; start = YES`, logs "being compiled (HM_SPEC_ASYNC)", then falls into the old
`if (wait && found == NULL && !mine)` block: it polls `_specialised` for 5 s (2500 x 2 ms) on the render thread and
returns before `if (start)`, so the `dispatch_async` never runs. Result: a 5 s render-thread block per new
configuration, the key stays `NSNull`, and the draw is left out for the life of the process.

Evidence (GPU-30, rgpu28c klog 2026-12-11 23:33:55-23:34:36, `backboardd` with `HM_DENY=A2Xghfc`): "being compiled" /
"failed or is not done in 5 s" pairs every ~5.8 s for `fixed_vert_lph_gen+fixed_frag_lph_cpf`, and backboardd
submitted 1-2 command buffers per 5 s (normally 60-300): the UI froze ~40 s. With `HM_SPEC_ASYNC=0` (the default,
kept in GPU-30) rgpu30a's backboardd specialised 26 configurations in 1-2 ms each from the stage cache, 0 left out.
`docs/learnings/hmetal.md` has the entry.

## Goal

`HM_SPEC_ASYNC=1` compiles on the queue and leaves the draw out only until the compile lands (no render-thread wait),
measured against `HM_SPEC_ASYNC=0` with a cold specialisation cache; promote it for `backboardd` only if it removes
visible cold-cache freezes without a visible missing layer.

## Steps

1. Fix the control flow: add `&& !start` to the old wait block's condition (or return after `start` is set and let the
   `if (start)` block run), so the async branch reaches `dispatch_async`. Keep the `else if` path for a key already
   being compiled (`NSNull`) returning NULL without waiting. Build HakiosMetal (`pa build hmetal task/GPU-32`) and check
   the generated source compiles for A620.
2. On the phone (overlay, `backboardd:HM_SPEC_ASYNC=1`), with the specialisation/stage cache cold (new configurations),
   open Control Center, long-press its modules, open Notification Center and Weather: expect "being compiled" once per
   configuration, then a completed async "specialise:" line, no "failed or is not done in 5 s", and backboardd submits
   at the normal rate (SWEET GPU 5 s lines).
3. Visual check of the same screens for a missing layer while a compile runs (`HM_UBWC_DISPLAY=0` for readable shots).
4. Compare cold-cache freeze lengths A/B (`HM_SPEC_ASYNC=0` vs `1`); decide whether to promote.
5. Same file, same build: `plugin.py:579` prints `HM_UBWC_MIN=unset(16x16)` when the key is unset, but the core's
   default is `512x512` (`texture.hpp:57`, restored by `58c1ecfb` on 2026-11-26 after `1fc19288` lowered it to 16x16;
   `hm-env.default` sets 512x512 too). Make the label say `unset(512x512)`. GPU-30's brief called this a live 16x16
   default: it is only this stale log text.

## Done when

- No render-thread wait in the async path (klog shows queued compiles completing), 0 lasting left-out draws.
- A/B numbers recorded; promoted for `backboardd` in `state/redfin.toml` only if it wins and nothing visibly goes
  missing; otherwise the fix is kept and the switch stays opt-in.

## Stop and report if

- The uber (unspecialised) program would have to draw to avoid a missing layer: it hangs the GPU, never allow it.

## Result log
- 2026-12-13 01:14 GPU-32/antigravity [rtr-0062 (FEDA2604)]: starting: read learnings hmetal (L1-L5) and gpu (L1-L31); created ~/wt/GPU-32 on main (1d1b5d30); applying HM_SPEC_ASYNC control-flow fix + async specialise log + HM_UBWC_MIN unset(512x512) label fix in plugin.py.
- 2026-12-13 01:30 GPU-32/antigravity [rtr-0062 (FEDA2604)]: merged: task/GPU-32 (302c2faf) into main (a54f707a), not pushed. Promoted HakiosMetal.bundle b2a3e72a77: fixed HM_SPEC_ASYNC=1 control flow (&& !start on 5s wait block) + second bug discovered live (HM_SPEC_STEAL worker check guarded with && !wait so wait==1 NSNull jobs actually compile) + async specialise completion log + stale HM_UBWC_MIN=unset(512x512) label. Cold-cache A/B (isolated empty cache in /var/local/scratch, reverted): HM_SPEC_ASYNC=1 (PID 4184) completed 32/32 async compiles, 0 sync waits, 0 'not done in 5 s', 0 encode hitches >50ms (max 47.9ms), 1 total HANG (boot GPU 306ms); HM_SPEC_ASYNC=0 (PID 4673) had 30 sync waits (1628ms total), 13 encode hitches >50ms, 6 encode freezes >100ms (max 331.3ms), 10 HANGs. Visual check (HM_UBWC_DISPLAY=0, reverted): Home/CC/Connectivity long-press/Brightness long-press/Spotlight all complete with 0 missing layers. mosaic.sh 16/16 exact ([], HM_SPEC_ASYNC=1). Kept HM_SPEC_ASYNC=0 opt-in for backboardd (warm cache hits in 1-2ms sync without dropping frame-1 static draws). Overlay dropped; HakiosMetal.bundle hash drift 0 on main.
