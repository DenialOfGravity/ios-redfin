# GPU performance & Metal iteration handbook (redfin / Adreno 620)

This guide covers the full GPU profiling, regression-testing, and shader-analysis toolchain for `HakiosMetal` on the
Pixel 5 (`redfin`, SM7250 / Adreno 620, chip ID `0x06020000`). Use it in order from fastest (0 s on WSL, no phone) to
heaviest (4–5 min live UI benchmark) so you catch shader, pixel, and scheduling regressions before spending phone time.

## The iteration ladder

| Step | Tool | Where it runs | Time | What it tells you |
|---|---|---|---|---|
| **0. Shader compile & reg pressure** | `tools/agent/prof/ir3sweep.sh` + `ir3sweep-diff.py` | WSL host (no phone) | ~0.4 s | Compiles every shader in a `.metallib` through `HakiosMetal`'s exact AIR→NIR→ir3 compiler for Adreno 620 (`instrs`, `alu`, `full_regs`, `half_regs`, `constlen`, `max_waves`, `spills`, `pvtmem`). |
| **0b. ir3 ISA disassembly** | `tools/agent/prof/stagedis.cpp` | WSL host | <1 s | Disassembles cached `.stage` blobs pulled from `/var/local/hmetal/cache` into Adreno ir3 assembly. |
| **1. Pixel-exact regression gate** | `tools/agent/prof/mosaic.sh` | Phone (`/var/local/scratch`), **no `backboardd` restart** | ~2–4 s | Runs `hmbench --frames 1 --warm 0` across `W1..W12` × `t256`/`ubwc`/`lin`/`astc` and verifies exact FNV-1a pixel checksums across any `HM_*` env flags. |
| **2. Microbenchmarks & HW counters** | `tools/agent/prof/perfrun.sh`, `texmatrix.sh`, `hmbench` | Phone (`/var/local/scratch`), **no `backboardd` restart** | ~10–30 s | Measures Adreno 620 hardware perf counters (`RBBM`, `SP`, `TP`, `UCHE`, `RB` via `kern.sweet_gpuperf`) and ms/layer across texture/RT formats. |
| **3. Live UI draw & thread diagnosis** | `drawcost.py` (`HM_TRACE=2`), `tprobe`, `tsample` + `tsample-top.py` | Phone (live `backboardd` / app) | ~5–15 s | Pinpoints expensive draws (`gpu` µs per draw index), thread scheduling/QoS starvation (`tprobe -t`), and CPU hotspots (`tsample`). |
| **4. Visual UI A/B diff** | `tools/agent/prof/abshots.sh` + `abshots-diff.py` | Phone (restarts `backboardd`) | ~45 s/val | Toggles an `HM_*` env switch, restarts render server, captures Home/CC/App Library PNGs, and diffs pixels. |
| **5. End-to-end 90 Hz UI pacing** | `pa fpsbench LABEL` + `pa benchsum A B` | Phone (live UI gestures) | ~4–5 min | Final truth: interaction-only frame consistency (on-time %, hitches, stalls, p95/p99, lost ms/s, GPU-bound share, hitch causes). |

---

## Step 0: Zero-phone shader sweep (`ir3sweep.sh` & `ir3sweep-diff.py`)

Whenever you change `phone/hmetal/upstream/src/compiler.cpp`, Mesa AIR→NIR lowering, or ir3 patches, sweep real Apple
`.metallib` files on WSL **before** building for the phone. Requires the local host Mesa build (`pa build hmesa <ref>`).

```bash
# Sweep QuartzCore's default.metallib for Adreno 620 (0x06020000, default)
tools/agent/prof/ir3sweep.sh /mnt/d/ClaudeProjects/iOS_Pixel5/research/ca-metallib/default.metallib

# Filter to a specific shader family and dump ir3 disassembly
IR3_SHADER_DEBUG=disasm tools/agent/prof/ir3sweep.sh -l -f fixed_frag_lph default.metallib

# Compare before/after a compiler or Mesa change
tools/agent/prof/ir3sweep.sh --tsv default.metallib > /tmp/base.tsv
# ... make compiler/Mesa change ...
tools/agent/prof/ir3sweep.sh --tsv default.metallib > /tmp/new.tsv
tools/agent/prof/ir3sweep-diff.py /tmp/base.tsv /tmp/new.tsv
```

**What to watch for:**
- `spill > 0` or `pvtmem > 0`: private-memory register spilling is catastrophic on Adreno 620.
- `wave` dropping (e.g. `16 -> 8` or `8 -> 4`): full/half register pressure crossed an occupancy boundary.
- `status ok->fail`: a lowering/ir3 change broke compilation of a real shader.

To disassemble a specific `.stage` file pulled from `/var/local/hmetal/cache` on the phone, build and run
`tools/agent/prof/stagedis.cpp` (build command is in its header comment).

---

## Step 1: Fast pixel-exact regression gate (`mosaic.sh`)

Before running `abshots.sh` (which restarts `backboardd` and sleeps 40 s per value) or `fpsbench`, run `mosaic.sh`
against any `HM_*` flag or new `HakiosMetal` build. It runs `hmbench` (`--frames 1 --warm 0`) across `W1..W12` and
`t256`/`ubwc`/`lin`/`astc` textures and checks FNV-1a pixel checksums byte-for-byte.

```bash
# Compare HM_GMEM_BINNING=1 and HM_FILL2D=1 against baseline (0 backboardd restarts)
tools/agent/prof/mosaic.sh "HM_GMEM_BINNING=1" "HM_FILL2D=1"

# Save a golden checksum table before editing HakiosMetal, then verify after rebuilding
MOSAIC_SAVE=/tmp/hm-golden.tsv tools/agent/prof/mosaic.sh
# ... rebuild & deploy HakiosMetal ...
MOSAIC_GOLDEN=/tmp/hm-golden.tsv tools/agent/prof/mosaic.sh ""

# Override resolution or cell list (default: 360x640, 20 cells)
MOSAIC_SIZE=1125x2436 tools/agent/prof/mosaic.sh "HM_GMEM=2"
```

Prerequisites on the phone: `/var/local/scratch/hmbench` and `/var/local/scratch/hmbench.metallib` (override with
`MOSAIC_BIN` / `MOSAIC_LIB`). Exit code is `0` on exact match, `1` with per-cell diff on any pixel mismatch.

---

## Step 2: Adreno 620 hardware perf counters & texture matrix (`perfrun.sh`, `texmatrix.sh`)

When you want to know *why* a draw is slow on Adreno 620 (ALU-bound vs. texture-fetch-bound vs. UCHE/memory-bound):

```bash
# Hardware perf counters per hmbench workload (60 frames each)
# Counter groups/indices are defined in tools/agent/sweetmon/a6xx-perfcntrs.json
tools/agent/prof/perfrun.sh "RBBM:0,SP:0,SP:1,SP:6,TP:0,UCHE:0" W8 W10 W12

# Compare with an HM_* switch
HMENV="HM_GMEM=2" tools/agent/prof/perfrun.sh "RBBM:0,SP:0,SP:1" W12

# Full-screen (1125x2436) texture-format x render-target matrix
tools/agent/prof/texmatrix.sh W12
tools/agent/prof/texmatrix.sh W11,W12 HM_GMEM=2
```

---

## Step 3: Live UI draw timing & CPU/thread scheduling (`drawcost.py`, `tprobe`, `tsample`)

### Per-draw GPU timestamps (`drawcost.py`)
Capture a live trace with `HM_TRACE=2` and `HM_TRACE_DRAW_TS=1`, then break down median/p90 GPU µs per draw index:

```bash
tools/agent/prof/drawcost.py trace.hmt --size 1125x2436 --min-draws 40 --top 30
```
Pair draw indices with `HM_PREFIX_DUMP` to see each draw's exact textures, blend state, and pushed constants.

### Thread scheduling, QoS & clock drift (`tprobe`)
When `fpsbench v4` shows a `swap->latch` gap or hitch that is **not** GPU-bound, inspect the render server's thread
scheduling policies, priorities, and real-time constraints with `tprobe` (built by `phone/tools/build.sh`, signed with
`task_for_pid-allow`):

```bash
# Inspect every thread of backboardd (policy, base/cur priority, RT constraint, CPU time, name)
pa sh "/var/local/bin/tprobe -t backboardd"

# Check clock consistency and timer coalescing / timed-wait jitter (~15 s)
pa sh "/var/local/bin/tprobe"

# Benchmark mach_absolute_time / clock_gettime cost (1M reads)
pa sh "/var/local/bin/tprobe -b"
```

### On-device Mach stack sampling (`tsample` + `tsample-top.py`)
When a process (`backboardd`, `SpringBoard`, or a game) burns CPU during an animation, sample its busiest thread (or
all threads with `-1`) and summarize the hottest images/offsets on WSL:

```bash
# 200 samples every 4000 us of backboardd's busiest thread, summarized on host
pa sh "/var/local/bin/tsample backboardd 200 4000" | tools/agent/prof/tsample-top.py

# Sample all threads (50 samples each)
pa sh "/var/local/bin/tsample backboardd 50 4000 -1" | tools/agent/prof/tsample-top.py
```

---

## Step 4 & 5: Visual A/B screenshots & 90 Hz UI pacing (`abshots.sh`, `fpsbench v4`)

- **UI visual A/B diff:** `tools/agent/prof/abshots.sh HM_FILL2D "0 1" gpu04` followed by
  `tools/agent/prof/abshots-diff.py`.
- **Final 90 Hz consistency benchmark:** run `pa fpsbench LABEL` (3+ runs per variant, back-to-back) and compare with
  `pa benchsum BASE NEW`. Follow the checklist in [../build-and-test.md](../build-and-test.md#before-you-quote-a-benchmark-number)
  before quoting any number.
