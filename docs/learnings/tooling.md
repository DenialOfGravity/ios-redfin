# Learnings: tooling

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn tooling --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 10:45 · STR-07/claude · rstr07b (046A6151) · observed
state ops are 'python3 tools/agent/state.py apply|diff ...' (there is NO ~/bin/state wrapper). 'pa build xnu <ref>' fetches <ref> from the LOCAL repo (REPO_URL defaults to $HOME/ios-redfin), so a COMMITTED local task branch (e.g. task/STR-03) builds directly without pushing; for an unpushed commit use ref 'NAME.bundle/BRANCH' (a git bundle under PF). 'pa build xnu' alone defaults to branch redfin-qol.
Evidence: 2026-12-04: ~/bin/state 'No such file or directory'; build.sh env.sh REPO_URL=$HOME/ios-redfin; built task/STR-03 + task/STR-07 directly

### L2 · 2026-12-04 10:45 · STR-07/claude · rstr07b (046A6151) · observed
state apply will NOT overwrite a path that was previously placed by 'pa put' - it treats it as unmanaged ('unexpected (not in the manifest)', 'manifest None, by pa ...') even when the path IS now in the manifest, and lists it MANUAL instead of installing. Re-'pa put' the new bytes to force it. Also: editing a shared PF staged file (state/files/<task>/X) during one task makes ANOTHER task branch's manifest sha for X stale -> that branch's state apply would try to revert X; sync the sha. 'pa get LOCAL REMOTE' requires LOCAL to be inside PF (the project folder).
Evidence: STR-07 2026-12-04: manifest had /var/local/lib/mishook.dylib but apply skipped it (old pa-put file); appleid-construct sha drift between task/STR-10 and task/STR-07; pa get to /tmp refused

### L3 · 2026-12-04 10:45 · STR-07/claude · rstr07b (046A6151) · observed
Class-dump Apple frameworks from the DSC under PF: $PF/apple-ref/16.7/dsc/dyld_shared_cache_arm64 with '~/bin/ipsw class-dump <DSC> <dylib-path> --class <regex>' (also 'ipsw dyld symaddr <DSC> _OBJC_CLASS_$_Name' to find the owning image, 'ipsw macho info --ent/--sig <file>'). ctx/ctx grep cannot see it (it is PF data, not the ~/ios-redfin repo). pa shot cannot read UBWC-compressed framebuffers (e.g. Settings) - the grab is hatched/unreadable, so some screens have no pixel screenshot.
Evidence: STR-05/07 2026-12-04: class-dumped AppStoreDaemon + InstalledContentLibrary; pa shot of Settings returned UBWC NOT READ layers

### L4 · 2026-12-04 15:10 · STR-11/antigravity · rstr07c (1C3955FB) · observed
Before scrubbing git secrets/PII, scan ALL local refs (git log --all -S) and raw objects in .git/objects, not just main: task branches can hold separate copies. Use python3 tools/agent/secret-scan.py [--staged] (auto-run by pa checkpoint and pa learn) to catch emails, altDSID, numeric DSIDs, and forbidden files before commit.
Evidence: 2026-12-04 STR-11 audit: git log --all -S caught hardcoded value on task/STR-05 storeprobe.m; secret-scan.py wired into track.py

### L5 · 2026-12-04 15:10 · STR-11/antigravity · rstr07c (1C3955FB) · observed
pa shot cannot read UBWC-compressed display surfaces (HM_UBWC_DISPLAY=1 / sweetubwc=2); disabling UBWC requires editing /var/local/hmetal/env and restarting backboardd (losing current app UI). A future host-side Adreno UBWC 3.0 decoder in mdp-layers.py (which already reads SRC0 + SRC2 meta) would enable screenshots without toggling UBWC.
Evidence: STR-08 on rstr07c 2026-12-04: pa shot returned UBWC NOT READ layers; mdp-layers.py lines 18, 105

### L6 · 2026-12-05 18:17 · DSP-04/claude · rdsp04b (C2A1817F) · observed
Since DSP-02 the scanout runs on DMA0 and VIG0 keeps ABL stale panel-buffer address, so fpsbench shot() (reads VIG0 SRC0) grabbed a black panel buffer for every page check; and pa shot composes only LM0 width (563 of 1125 cols under DS). To see a UBWC-less frame: state set kern.sweet_ubwc_disp 0 --temp, restart backboardd, read DMA0 SRC0 (0x0ae25014) and fb-shot.py RAW PNG 1 1125x2436:4608.
Evidence: logs/bench/dsp02-dma-*.png all ~1 KB black; DSP-04 rdsp04b canvas shots via DMA0 SRC0
- CONTRADICTED 2026-12-05 22:38 by audit/gemini on rdsp06a1 (94802A4F): Fixed by DSP-04 (8b29f9c0) and DSP-05 (8f48917b): fpsbench shot() checks CTL0 for DMA0 and mdp-layers.py/pa shot compose full Source Split LM0+LM1 width across DMA0-2/VIG0-1 (note: pmemsnap and pa-session.sh still hardcode VIG0 -> tracked in DSP-07)

### L7 · 2026-12-06 16:00 · KMV-08/claude · rtr-0009 (4C0FD015) · observed
pa train boot carries only queued tasks: another agent's train boot drops your running kernel while your overlay stays mounted (phone then runs main kernel + your userland). Re-enqueue the running constituents (pa train status --json: booted.constituents, same sha, --allow-coexist) next to yours before booting. A full pa state apply by another agent also put main's files back over an active overlay (it stayed listed active) and sync-post-boot did not restore them: check the overlay paths' sha256 on the phone right before a boot.
Evidence: 2026-12-06: rtr-0006 (DSP-07 only) replaced rtr-0005 (KMV-07+08) at 13:50 with KMV-07 overlay mounted -> / read hfs; GPU-18 state apply 15:46 reverted KMV-08 overlay launchd.plist/sweet-sysctl.conf (phone ff6b6758 vs overlay e5eef7c2), rtr-0008 booted with main plist

### L8 · 2026-12-06 16:00 · KMV-08/claude · rtr-0009 (4C0FD015) · observed
pa overlay add --manifest diffs the task manifest against current main: a task branch behind main installs main's newer files back at their old version (it re-installed an old /var/local/bin/pmemsnap). Merge main into the task branch before overlay add. Overlay deltas also cannot remove [sysctl] keys, and an empty composed [sysctl] does not re-render sweet-sysctl.conf: put the conf explicitly (pa overlay put) to test an empty one.
Evidence: KMV-08 2026-12-06 15:50 overlay add printed install /var/local/bin/pmemsnap; state.py overlay delta (sysctls only for task keys != base) and sync step 3 (composed.get(sysctl) guard)

### L9 · 2026-12-09 09:04 · HK-07/antigravity · rsv05c (68A93C14) · observed
WSL has xtool 1.24 (/usr/local/bin/xtool) + Darwin SDK (~/.swiftpm/swift-sdks/darwin.artifactbundle) for iOS app builds, but no xcrun: Apple metal compiler and xctrace in the bundle are arm64 Mach-O and cannot run on Linux; compile Metal shaders at runtime (device.makeLibrary(source:options:)) and enable validation/HUD in-app.
Evidence: Observed 2026-11-30 on WSL x86_64; migrated from Claude-only memory so Gemini/MCP sessions see it too

### L10 · 2026-12-09 19:46 · scan/claude · rtr-0014 (CD376B41) · observed
Upstream clang (localbuild, clang 24.0.0git) never defines __ARM_ARCH_8_2__ (Apple clang does), so XNU's os_atomic stays on LL/SC (OS_ATOMIC_USE_LLSC=1), the ticket lock skips CASA and cswitch skips UAO save/restore, though the CPUs have LSE; FP16 reporting is unaffected (it reads ID_AA64PFR0_EL1). Fix: -D__ARM_ARCH_8_2__=1 in MACHINE_FLAGS_ARM64_SWEET (SYS-11).
Evidence: clang -target arm64-apple-macos14.0 -mcpu=cortex-a55+crypto -dM -E: __ARM_ARCH 8, __ARM_FEATURE_ATOMICS 1, no __ARM_ARCH_8_2__; built DEVELOPMENT_ARM64_SWEET kernel (2026-12-06): 159 CAS, 856 LD<op>, 148 SWP, 272 LDXR, 212 STXR in __TEXT_EXEC

### L11 · 2026-12-10 02:29 · SYS-11/pi · rtr-0025 (6606E940) · observed
xnu-clang-ccache must bypass ccache for .s/.S files: Darwin clang treats lowercase .s as assembler-with-cpp, whereas ccache treats .s as plain assembler and ignores -D macro changes, serving stale cached .o files
Evidence: SYS-11 2026-12-10: first build with -D__ARM_ARCH_8_2__=1 served cached cswitch.o (0 UAO) and machine_routines_asm.o (ldaxr/stxr instead of casa); rebuilding with PA_CCACHE=0 emitted 6 UAO ops and casa in _hw_lck_ticket_reserve_orig_allow_invalid

### L12 · 2026-12-11 14:21 · PWR-13/claude · rtr-0060 (A58D607E) · observed
From Windows, plain `wsl bash -lc STRING` hands STRING to the default shell first, so $VARS assigned inside it arrive empty (wsl joins its arguments); `wsl -e bash -lc STRING`, a script file (wsl -e bash FILE) or a heredoc into `wsl -e bash -s` keep them.
Evidence: 2026-12-11 HK-07: wsl bash -lc \x27x=1; echo [$x]\x27 printed [], wsl -e bash -lc printed [1]; an earlier pa checkpoint text lost its $(git rev-parse) sha the same way

### L13 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
No HakiosMetal[PROC] lines in a klog window is not evidence that nothing happened: on rgpu30a, backboardd (pid 61, started at boot) logged only until 23:51:08 and then nothing for an hour, so 'no left-out draws' could not be read from it. Before concluding from an absence, show that the process logged something in that window, or reproduce the event (e.g. a render restart plus the UI path) and grep for the positive line.
Evidence: GPU-30 2026-12-12: klog-1797029344 holds 108 HakiosMetal[backboardd lines, all <= 23:51:08; after sweetctl render the new backboardd 1342 logged 26 'specialise (waited for' lines within 20 s of opening CC

### L14 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
pa usage traps: 'pa klog N' does not mean the last N lines (N is taken as the log PA); use pa klog --last SECONDS --grep RE (it also refreshes logs/klog.txt). 'pa get' writes only inside the project folder (LOCAL: a path in the project folder). From the Windows Bash tool, a script run as 'wsl -e bash FILE' is a non-login shell without pa on PATH: use 'wsl -e bash -l FILE', and prefix MSYS_NO_PATHCONV=1 so Git Bash does not rewrite /mnt/... arguments into C:/Program Files/Git/mnt/....
Evidence: GPU-30 2026-12-12: 'pa klog 6000 > f' gave a 1-line file; pa get to /tmp refused; 'wsl -e bash FILE' -> 'pa: command not found'; Git Bash turned /mnt/c/... into 'C:/Program Files/Git/mnt/c/...'
- CONTRADICTED 2026-12-12 01:15 by HK-09/claude on rgpu30a (FEDA2604): fixed in HK-09 (main 2026-12-12): pa klog N now means --tail N and a bad argument prints the usage on stderr; pa get's error now says LOCAL must be under the project folder. The wsl -e bash -l FILE / MSYS_NO_PATHCONV=1 part still holds (see the next entry)

### L15 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
Undoing an owner's SweetControl changes: /var/local/sweetctl/changes.log has every sweetctl write with a timestamp (filter from the time to return to). The first change to a file leaves FILE.pre-sweetctl (or FILE.pre-sweetctl-absent). Revert with the same tool (sweetctl kv-del / kv-set / write), check with state diff that the 'flag' group is gone, then sweetctl render so backboardd/SpringBoard reread the env. Do not use state apply for this when the diff carries unrelated older drift: it would also install that (here a missing vtvenc.dylib). kern.sweet_nfc_probe reads back a probe count, not a setting (writing 1 runs one read-only probe).
Evidence: GPU-30 2026-12-12 00:41-00:51 owner changes (HM_CULL, mtl2-env SWEET_MESA_CACHE/ENCTHREAD/RENDER_PRI, LUMA_BOOST, sweetfps, sweethud) reverted 00:55; state diff flag group gone; state apply --dry-run listed the vtvenc install

### L16 · 2026-12-12 01:01 · GPU-30/claude · rgpu30a (FEDA2604) · observed
Taking over another agent's task: re-check its claims against the raw artifacts before reporting or merging. In GPU-30 the handed-over summary failed on 0-byte klog captures, an 'App Library' shot byte-identical to the CC shot, a replay-bench 'verification' with 0 runs (reset failed), a 360 pt A/B whose cc phase had 2 frames, a thermal test sent over a dead path (nc UDP), and 'left out cleanly' lines that were 5 s render-thread stalls. Check file sizes, run counts, per-phase frame counts, image hashes and klog rates (SWEET GPU submits per 5 s) first.
Evidence: GPU-30 handover 2026-12-12 (gemini-neon quota): logs/analyses/gpu30/*_klog.txt 0 B, logs/shots/gpu30-*-applib == *-cc, replay-bench gpu30_all-235509 '0 run(s)', rgpu28c klog 23:33:55-23:34:36 backboardd 1-2 submits/5 s

### L17 · 2026-12-12 01:15 · HK-09/claude · rgpu30a (FEDA2604) · observed
From the Windows side: a script run as 'wsl -e bash FILE' is a non-login shell without ~/bin on PATH ('pa: command not found'); run 'wsl -e bash -l FILE'. From Claude's Bash tool (Git Bash), prefix MSYS_NO_PATHCONV=1, else /mnt/... arguments become 'C:/Program Files/Git/mnt/...'.
Evidence: GPU-30 2026-12-12: thermal_test.sh via 'wsl -e bash FILE' -> pa: command not found x18; bash -l ran it; apply_results.sh path rewritten by Git Bash until MSYS_NO_PATHCONV=1

### L18 · 2026-12-12 02:18 · GPU-31/claude · rgpu30a (FEDA2604) · observed
pa state revert of a kern.* sysctl with no manifest value does not restore the value it had before state set --temp (no original recorded): it says left at N and keeps the experiment value. Restore by hand with state set ORIG --temp, then state revert.
Evidence: GPU-31 2026-12-12 02:18: kern.sweet_edge_pref 1 -> 2 (state set --temp), revert: no manifest value and no recorded original: left at 2
