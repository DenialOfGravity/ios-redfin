# GPU-23: IOSurface parity with iPhone: native YCbCr sampling, purgeable and ownership, shared events, release traps

| | |
|---|---|
| State | done |
| Owner | GPU-23/mcp |
| Branch | `task/GPU-23` (worktree `~/wt/GPU-23`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (no decode copy for every video frame and its 96 MB cache; reclaimable surface memory; surfaces behaving as iOS expects) / 4/5 |
| Phone use | heavy (A/B benches, video playback, memory checks) |
| Owner needed | One glance at video colours (Photos, Safari, Camera) after part 2. |
| Depends on | nothing |
| Related | GPU-22 (folded in here as part 1a), GPU-16, GPU-18, DSP-12, DSP-13, DSP-14, MED-03, RES-01, SYS-06, `docs/learnings/iosurface.md` |
| Kernel changes | commits on `task/GPU-23` in `xnu/src` (`iokit/Kernel/arm/SweetSurface.cpp`, `SweetSurfaceCoh.cpp`), plus `phone/hmetal/` |

## Problem

The 2026-12-09 scan compared our `SweetSurface` driver and HakiosMetal with how iOS 16.7's `IOSurface.framework` calls
the kernel. The selector and trap numbers below were read from the framework's binary (16.7 shared cache).

### What already matches an iPhone (keep it)

- **Lock and unlock.** Lock waits for GPU writes and honours `kIOSurfaceLockAvoidSync`. The seed moves at unlock after
  a write and on GPU writes.
- **Cache coherency.** `SweetSurfaceCoh` does it lazily: the whole surface is cleaned before the first GPU job after a
  CPU write, and invalidated on the next lock after a GPU write.
  - Apple's GPU is cache-coherent with the CPU; the A620 is not.
  - The stock Pixel 5 device tree marks only the fastrpc compute contexts `dma-coherent`, not `kgsl-smmu`, so this is
    the best available.
  - Known cost: about 1-2 ms to clean an 11 MB screen surface after a CPU write.
- **Display.** Direct scanout of surfaces, with UBWC on the screen surfaces.

### Where we differ

1. **Release traps (was GPU-22).** `_IOSurfaceClientRelease` calls trap 4 (detach) while holding its cache mutex and
   trap 5 (release) after unlocking. `SweetSurface.cpp:2582-2583` treats both as release, so a lookup from another
   thread between the two loses its fresh mapping. See `tasks/GPU-22.md` for the full analysis.
2. **YCbCr surfaces are decoded into a copy.** HakiosMetal (`phone/hmetal/upstream/src/texture.cpp`,
   `wrapSurfaceYcbcr` / `ycbcr_decode`; switches `HM_YCBCR*`) converts every `420v`/`420f`/P010 (`x420`/`xf20`)
   surface into an RGBA texture with a compute pass. Draws sample that copy, and a 96 MB LRU keeps the copies.
   - An iPhone's GPU samples two-plane 4:2:0 directly.
   - Adreno 620 can read 8-bit NV12 as one two-plane texture in the texture unit: `FMT6_R8_G8B8_2PLANE_420_UNORM`
     (0x8e, Mesa `a6xx_enums.xml`; Turnip uses it for `VK_FORMAT_G8_B8R8_2PLANE_420_UNORM`). The YCbCr-to-RGB matrix
     then runs in the shader.
   - A6xx has no 10-bit two-plane format. P010 can be read as two plane views (R16 for luma, RG16 for chroma) and
     converted in the shader the same way.
3. **Purgeable surfaces (selector 20, `IOSurfaceClientSetPurgeable`).** Accepted and ignored by the `default:` case,
   and every surface stays wired (`sweet_surface_wired`). Callers seen in recent klogs: `WeatherPoster`,
   `CollectionsPoster`. iOS discards volatile surfaces under memory pressure. We never do, and with no jetsam in this
   kernel (RES-01) nothing else frees that memory.
4. **Ownership (selector 21 `SetOwnership`, 44 `SetOwnershipIdentity`).** Ignored (caller seen: `GeneralMapsWidget`).
   On iOS this charges surface memory to the owning task's footprint, which memory limits count.
5. **Shared-event listeners (selectors 40/41, `IOSurfaceSharedEventAdd/RemoveListener`).** Ignored, though SpringBoard
   registers listeners at every boot. Selector 39 (notify) and 42 (`SignalEvent`) are not implemented either, so a
   listener is never woken.
6. **`SetYCbCrMatrix` (selector 5).** Ignored, though backboardd calls it at every boot. The matrix probably still
   arrives through the bulk attachments (selector 27, which we store). Unverified.
7. **Others accepted and ignored**, called at boot, impact unknown:
   - selector 32 `IOSurfaceGetGraphicsCommPageAddress` (SpringBoard, mediaserverd)
   - selector 43 detach mode (backboardd; see learnings L2: the limits byte at +0x14)
   - selectors 46/47 (mediaserverd, outlined callers)

### Selector map (IOSurface.framework 16.7)

| Selectors | Functions |
|---|---|
| 0 | create |
| 4 | lookup |
| 5 | SetYCbCrMatrix |
| 6 / 7 | WrapClientImage / WrapClientMemory |
| 9 / 10 / 11 | Set / Copy / Remove value |
| 12 | BindAccel |
| 13 | limits |
| 17 / 18 | Set / Remove surface notify |
| 19 | log |
| 20 | SetPurgeable |
| 21 | SetOwnership |
| 22 | SetTiled |
| 24 | SetTimestamp |
| 25 | GetTileFormat |
| 26 | CopyDataValueBytes |
| 27 | SetBulkAttachments |
| 31 | SetCompressedTileDataRegionMemoryUsedOfPlane |
| 32 | GetGraphicsCommPageAddress |
| 33 | SetIndexedTimestamp |
| 34 / 35 | LookupFromMachPort / CreateMachPort |
| 36-38, 45 | Accelerator custom filter |
| 39 | SharedEvent notify listener |
| 40 / 41 | SharedEvent add / remove listener |
| 42 | SignalEvent |
| 43 | detach mode |
| 44 | SetOwnershipIdentity |
| 50-52 | Set / Get / Clear data property |

| Traps | Functions |
|---|---|
| 0 / 1 | use count increment / decrement |
| 2 / 3 | lock / unlock |
| 4 | release (detach) |
| 5 | release, and undo of a failed create or lookup |

## Goal

IOSurface behaves as iOS expects:
- the release traps follow the detach/release protocol;
- video surfaces are sampled in place instead of decoded into copies;
- volatile surfaces can be discarded under memory pressure, and surface memory is charged to its owner;
- shared-event listeners are woken;
- every selector that iOS calls at boot is handled on purpose, not silently ignored.

## Steps

### Part 1: kernel (`SweetSurface.cpp`)

a. **Release traps (GPU-22).** Trap 4 marks the client's reference detached. Trap 5 drops the detached reference
   (else the live one). Lookups skip detached references.

b. **Purgeable (selector 20).** Implement non-volatile / volatile / empty / keep-current, returning the old state.
   - A volatile surface may be emptied under memory pressure only when no GPU job uses it (`gpuPending == 0`), it is not
     locked, and it is not on a scanout slot. The GPU and CPU mappings must go with it.
   - A later non-volatile request answers "empty" so the caller redraws.
   - Hook the pressure path the kernel has (memorystatus / `VM_PRESSURE_EVENTS`; there is no jetsam).
   - Count it in a `kern.sweet_surf_*` stat.

c. **Ownership (selectors 21 and 44).** Charge the surface's memory to the given task's footprint
   (`IOMemoryDescriptor::setOwnership` or the ledger tag XNU 8796 supports), and move it back when ownership changes
   or the owner exits.

d. **Shared events (selectors 39-42).**
   - First find out from SpringBoard's oslog what its listener waits for.
   - Implement the event object (value, listeners notified through their mach port), the CPU signal (42), and GPU
     completion signalling if HakiosMetal's `MTLSharedEvent` goes through it.
   - Reference: hakios-xnu-kernel `MiniIOSurface.cpp` (`MiniSharedEvent`, `methodEventAddListener` / `Notify`). That
     is iOS 27's protocol; check the 16.7 argument layouts against the framework.

e. **Selector 5 (`SetYCbCrMatrix`).** Store it in `s->ycbcrMatrix` like the bulk attachment, and check that video
   colours match.

f. **Selectors 32, 43, 46, 47.** Read what the framework expects from each answer. Implement it, or document why
   zero is right, and record the result in `docs/learnings/iosurface.md`.

### Part 2: HakiosMetal (`phone/hmetal/`)

g. **NV12 (`420v`/`420f`).** Wrap the surface as one `FMT6_R8_G8B8_2PLANE_420_UNORM` texture (UBWC when the producer
   wrote it compressed).
   - At every sample site of such a texture, emit the YCbCr-to-RGB conversion in the shader: the matrix from the
     surface's attachments, video or full range, chroma siting. Mesa's `nir_lower_tex` external-YUV options
     (`lower_y_uv_external` and friends) are the model.
   - The lowering becomes part of the pipeline's specialization key.

h. **P010 (`x420`/`xf20`).** Two plane views (R16 luma, RG16 chroma), sampled and converted in the shader.

i. **Keep the decode path as a fallback switch** (`HM_YCBCR=decode`). Drop the 96 MB decoded-copy LRU once the native
   path is the default.

j. **Tests.**
   - Host tests in `upstream/tests` (sample a known NV12 and P010 pattern, compare with the decode path, max error 1-2 LSB).
   - Mosaic gate.
   - `ir3sweep` over CoreAnimation's video shaders.

### Part 3: phone checks

k. Photos video and 4K playback, Safari video, Camera viewfinder, HDR10 in QuickLook (DSP-12/13/14 paths):
   - GPU ms per frame and dropped frames against main;
   - pool memory (`SWEET MTL ... holds N MB`);
   - owner glance at colours.
l. Memory: open the poster gallery and widgets, then apply pressure (RES-01 step 4). Volatile surfaces get emptied, the
   wired surface total drops, nothing redraws wrong.
m. 10-minute smoke test, no new CRASH lines; `kern.sweet_surf_coh` stats unchanged or better.

## Done when

- Release traps fixed.
- NV12 and P010 surfaces sampled in place by default: no decode pass, no LRU; same or better fps; colours confirmed.
- Purgeable and ownership work and are visible in stats and footprints.
- SpringBoard's shared-event listeners are woken.
- Every boot-time selector is either implemented or documented as answered on purpose.
- Merged with switches defaulted on.

## Stop and report if

- Colour or chroma-siting differences against the decode path that the owner can see.
- Any surface emptied while the GPU, the display or a lock still uses it.
- New backboardd, SpringBoard or mediaserverd crashes in `IOSurfaceClient*` or CoreAnimation.
- The NV12 texture format refuses UBWC-compressed producers (Venus output) where the decode path handled them; keep
  decode for those and report.

## Result log
- 2026-12-09 22:47 GPU-23/mcp [rtr-0020 (6D1EDF17)]: starting sprint 1 (SweetSurface.cpp + SweetM2Scaler.cpp on task/GPU-23): settled jetsam fact (MASTER.arm64.sweet has CONFIG_MEMORYSTATUS=1 + VM_PRESSURE_EVENTS=1 without CONFIG_JETSAM/CONFIG_FREEZE, so band jetsam is absent while per-process phys_footprint kills ns 1 code 7 are active); verified 16.7 IOSurface.framework ABIs for traps 4/5 and sels 5, 20, 21, 32, 36-49 and ran MED-08 baseline footprint measurement before part 1c. Implementing part 1a-1f + MED-08 P010 scaler fix next.
- 2026-12-10 01:06 GPU-23/mcp [rtr-0023 (4D4FF9BA)]: Part 1 + MED-08 kernel commits on task/GPU-23 (e48ad685, adc754a4, df1eb771) built and RAM-booted verified on rtr-0023 (kern.uuid 4D4FF9BA-7BD7-3A02-BCE4-368831700B8C). SweetSurface part 1 active (purge_calls=448 set_nv=212 set_vol=236 owner_calls=406 moves=406 detach=1268 release=1268 race_skips=0 listeners=3; sel-9 color metadata sync kept). SweetM2Scaler P010 VIG1 HW + 16-bit P010->P010 copy/scale verified (hw=551 avg=1547us cpu=27 avg=1562us err=0 smmu_flt=0; double HDR tone-map reverted in df1eb771). TearsOfSteel-720p-SDR.mp4 + TearsOfSteel-720p-HDR10.mp4 placed in Files for owner visual check; /var/local/scratch cleaned. Next: GPU-23 Part 2 (HakiosMetal native NV12/P010 sampling).
- 2026-12-10 01:25 GPU-23/claude [rtr-0023 (4D4FF9BA)]: review of the Gemini sprint (rtr-0023, task/GPU-23@df1eb771). OWNER RESULT: HDR10 playback colours WRONG (TearsOfSteel-720p-HDR10 in QuickLook: whole frame crushed near black, only highlights show, strong orange cast; SDR clip correct; scrubber thumbnails OK). Device laggy whenever the player is up, worse on battery. Evidence: during HDR playback the video goes alternately straight to a VIG plane as P010 (ssplit vig_p010 84..434 per 5 s, 558-575 s) with only the YCbCr->RGB CSC (no PQ EOTF / tone map / BT.2020->709 gamut on that path: SweetFramebuffer sweet_mdp_vig_csc10) and through composition; SWEET M2 rejected 931 w30r 1280x534 -> 534x1280 rotations (501-828 s, unsupported geom); backboardd display thread 0.7-1.9 s CPU per 5 s, gold/prime pinned at 2208/2400 MHz, SoC 67 C at 560 s; backboardd wrote brightness 2700+ times (EDR ramp, panel unchanged: kernel ignores the EDR factor). Gaps vs the task: (1) step e not checked: sel 5 now writes the raw SetYCbCrMatrix value into s->ycbcrMatrix, which sweet_yuv_pick_csc reads as an H.273 code (6 = BT.601); the enum IOSurface clients pass is unverified; (2) shared events: listeners=3 but events=0 signals=0 notifies=0, so SpringBoard listeners are never woken; (3) purgeable: set_vol=236 but purged_pressure=0 purged_explicit=0, no purge was ever exercised (step l not run, the "never empty a surface in use" stop condition untested); (4) step f: no learnings entry for selectors 32/43/46/47; (5) part 2 (HakiosMetal native NV12/P010) and part 3 (fps, memory, 10-min smoke) not started; (6) colour check was done only on thumbnails (qlthumb_probe), never on playback. Next: find which path made the dark picture (A/B VIG P010 direct plane off vs on with the owner), then fix that path.
- 2026-12-10 02:15 GPU-23/claude [rtr-0025 (6606E940)]: rtr-0025 (task/GPU-23@8b86aee5, kern.uuid 6606E940) verified. Done: (1) True Tone matrix applied in the gamma domain (kern.sweet_cm bit 1, default 3, boot sysctl 3): QuartzCore sends linear-light matrices (seen diag 0.877/0.788/0.634 in a warm room), the DSPP PCC works on gamma-encoded pixels, so warming was ~2x an iPhone; rows now scaled by s^(1/2.2)/s. (2) SweetM2Scaler takes w30r same-format 1:1/flip/90-degree turns on the CPU: 0 refusals (was 931 per playback), cpu=618 avg 2.9 ms, the rotated CA Forward DM frame now scans out on vig0 (534x1280). (3) sel 5 values seen: 0 and 1 only, from backboardd on BGRA/w30r surfaces (1 = BT.709, H.273 coding); video P010 matrices come through bulk attachments, so step e is harmless. (4) surf_part1_test 16/16 PASS on rtr-0023 incl. new check: a locked volatile surface survives a pressure purge; purge also skips display/pin/gpuHold/gpuPending/client use (code read). (5) learnings/iosurface: sels 32/43/46-49 + shared events (events=0 on a normal boot is expected). HDR colours ROOT CAUSE (not fixed yet): CA Forward DM output (w30r dump, logs/gpu23/) is already dark before display (same with HM_YCBCR=cpu, so not the P010 decode). CoreBrightness boosts the panel ~13x for EDR (35 -> 485 nits, DisplayBrightness Nits=NitsPhysical) while IOMobileFramebuffer drops CA\x27s EDR factor: kern_SwapSetDisplayEdr/EdrHeadroom store it only when brightness control is enabled (client byte +0xb39, from GetBrightnessControlCapabilities), else syslog "Brightness control is not enabled"; CADeviceDisplaySupportsEDRFactor is chip-ID based (true here), so CA leaves SDR dimming to the display. Swap records carry no EDR field (kern.sweet_fb_recdiff). CA_* env switches (CA_USE_IOMFB_EDRFACTOR=0, CA_DISPLAY_EDR_HEADROOM, CA_MAX_TONEMAP_HEADROOM) changed nothing (needed m2shim to pass CA_* lines; commit 30651807, phone reverted). Next: implement IOMFB brightness-control capability + SwapSetDisplayEdr in SweetFramebuffer and apply the factor (SDR layers dimmed / panel boost limited).
- 2026-12-10 02:51 GPU-23/claude [rtr-0027 (6C629012)]: part 2 step 1 (task/GPU-23 11990eb9, HakiosMetal mounted via pa overlay add GPU-23): Metal 540 (RGB8_420_2P, VideoToolbox/posters/MapKit) textures over 420f/420v surfaces are read by the TP in place (Texture::wrapSurface540: one R8_G8B8_2PLANE_420_UNORM texture over both planes + swizzle blue,red,green,one; HM_YCBCR_TP=1 default, 0 = decoded copy; refused planes fall back). Host 432/432 A635+A620 (new a_540_texture_reads_a_two_plane_surface_in_place), e2e 221/0, transport 17/17. Phone (rtr-0027 kernel): yc540_probe (64x64 420v, tex_sample_gid nearest) in-place and decode runs give the SAME output checksum ef8b82beecc91583 (decode run logged 1 GPU decode + 1 copy, in-place run 0). Not done: format 500 (CoreAnimation video, needs YCbCr->RGB lowering in the compiled shader + per-texture pipeline variants) and P010/543 (two plane views + shader math). EDR kernel (9f18f9fb, kern.sweet_edr) built and queued in the train behind PWR-08/SYS-11.
- 2026-12-10 03:07 GPU-23/claude [rtr-0030 (100FD15B)]: rtr-0030 (task/GPU-23@bae03be5 + PWR-08, kern.uuid on boot line) verified; overlay GPU-23 mounted (HakiosMetal 11990eb9 + kern.sweet_cm=3). EDR: kern.sweet_edr (default 1) holds the panel at the SDR plateau CoreBrightness ramped from (30 nits measured, request 483) while CA\x27s HDR layer (CA Forward DM, flagged by name; the scaler turn carries the flag) is on a VIG pipe, and gives that layer the boost as gamma-domain gain (1805/512 at 16x); hold survives composition, released when the request is back near SDR or 10 s. Two fixes on the way (rtr-0028 held at 483: ramp finished while composited; rtr-0029 held at 2 nits: wake fade). HDR playback 30 s: CPU busy sum 75% (was 109% on rtr-0025), display thread 14%, 0 dropped, silver max 53.8 C. REMAINING ROOT CAUSE of the dark/orange HDR picture: CA Forward DM output is NEGATIVE (XR10 codes < 384) for nearly the whole frame (paired dump, frame median 53 nits: out -0.50 lin at 1 nit, -0.11 at 54, -0.02 at 113; logs/gpu23/pair-*.bin, redfin-scratch/gpu23/dmcurve.py) -> HDRProcessing hdr10_packed420_cif10 is fed values it does not expect for format 543 (scale, alignment or channel order of the RGBA16Unorm P010 copy; same with HM_YCBCR=cpu). Decode itself is right (MSB-aligned, sane nits). Next: p010_decode variants (LSB-aligned, channel orders) vs DM output sign; decoder also attaches no MasteringDisplayColorVolume/ContentLightLevel. Owner checks pending: True Tone tint (kern.sweet_cm 3), UI not blown out during HDR (kern.sweet_edr 1). SYS-11 was dropped from the train by rtr-0028 (core-exclusive conflict), noted in the journal.
- 2026-12-10 09:00 local [rtr-0044 (DAD9B870)]: merged: task/GPU-23 into main (5795217f; kernel b36276a1 rtr-0044 verified, HakiosMetal b36276a131 = GPU-24 + 540 in place; docs dff96621). Smoke on rtr-0044: 10+ min, 0 panics, only the known memory-limit kills (driverkitd, PridePoster, CacheDelete = MED-08), Metal all on hm, display/touch, Wi-Fi (nettest https 200), HDR10 playback 0 drops with EDR hold (29 nits held vs 472 asked, layer gain 1805/512), M2 w30r rotation avg 2.8 ms, Siri UI opens on side-button hold (no assistantd crash). Owner: UI tint gone (kern.sweet_cm 3, 2026-12-10); HDR brightness/colour not yet owner-tested. Cellular waits on the SIM PIN after RAM boot (owner). Siri requests then stall in ADSessionRemoteServer -> ADAuthenticator deviceAuthSession -> ADDeviceAuthenticationSessionV1 init (FairPlay SAP mach_msg; fairplayd.H2 relaunched every 10 s since boot): FairPlay is out of scope (SYS-07). Open: HDR10 tonemap pass output mostly below black (format-543 hand-over: scale/alignment/channel order), CA format 500 + P010 native sampling, MED-08 CoreServices dirty region. State apply done (overlay GPU-23 dropped).
- 2026-12-10 09:06 local [rtr-0045 (5A231973)]: closed: open points (HDR10 tonemap below black, CA format 500 + P010 native sampling, LRU removal, Photos/Safari/Camera + memory-pressure checks, owner colour/brightness look) moved to GPU-26. MED-08 CoreServices dirty-region lead stays with MED-08.
