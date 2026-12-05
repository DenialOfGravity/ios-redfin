# Learnings: cellular

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn cellular --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 23:31 · TEL-12/antigravity · rtel12d (8B44402C) · observed
sweet_cc_datacap (CommCenter 20H392 offset 0x3cb48c, patch 1156) is an uncalled DataAPNSettings primary vtable +0x460 stub, not vf438 (0x100b3a82c checkActivationStatusBeforeActivate). Cellular data activates natively on cold boot with kern.sweet_cc_datacap=0 and unmodified CommCenter (CS_VALID=1 CS_DEBUGGED=0).
Evidence: rtel12d (837d3ca1, kern.uuid 8B44402C-39D3-37DA-B171-588113F54FFB): CommCenter[100] csflags=0x26000001, dp stage 2 ip 10.29.67.115, cellular_connect_ok=1 to 1.1.1.1:80

### L2 · 2026-12-04 23:31 · TEL-12/antigravity · rtel12d (8B44402C) · observed
Real ABM boot (SBB_REALBOOT, kern.sweet_bb |= 0x40) eliminates the shouldBoot() dyld shared-cache COW patch (0x1ae1df4a8) when Preboot Mav17 firmware is unpacked from /usr/standalone/update/Mav17.Release.bbfw. AppleBasebandPCIInterface MUST override matchPropertyTable() on ABPInterfaceProtocol/ABPInterfaceIndex (libPCITransport matches top-level keys without IOPropertyMatch) and publish an idle refs pipe (ABPInterfaceIndex=3) or rfs.mod.client loops RemoteFSSyncError every 10 s.
Evidence: rtel12a/rtel12b/rtel12d: BHI regreads 3 images 1 (238208 B), sahara complete 1 resets 0 odd 0 in 33 ms, refs opens 1 (1 live)

### L3 · 2026-12-04 23:31 · TEL-12/antigravity · rtel12d (8B44402C) · observed
Under real ABM boot, CommCenter honors locationd HardReset requests: if sweet_qmux.c returns static PDS_GET_SVC_STATE tracking=INACTIVE after PDS_SET_AUTO_TRACKING when /var/local/loc.on is absent, locationd triggers AP-triggered locationd PDS - wrong tracking state every 35 s. sweet_loc.c/sweet_qmux.c must serve stateful PDS replies and GPS_SERVICE_STATE_IND even without loc.on (without waking loc_thread or Qualcomm LOC hardware).
Evidence: rtel12c (35s reset loop) -> rtel12d (837d3ca1): PDS(06) 0/73/0/0, bbresets 0, sahara complete 1 resets 0 over 608.9s uptime

### L4 · 2026-12-05 19:43 · DSP-04/agent · rdsp04b (C2A1817F) · observed
No cellular indicator / SOS in the status bar is NOT a display issue: CommCenter reaches SIM Ready (auto PIN unlock after one QMI_ERR_DEVICE_NOT_READY retry) and kRegisteredRoaming on LTE ~60 s after boot, NAS SIG_INFO inds flow every ~3 s, yet SpringBoard's STTelephonyStatusDomainData keeps cellularRadioCapabilityEnabled=NO, serviceState/cellularServiceState 'No Service', serviceDescription 'Searching' (transiently 'Emergency Only'/'SOS only' -> the SOS glyph). With capability NO the notch status bar drops the cellular item entirely. Look at what feeds cellularRadioCapabilityEnabled (CoreTelephony radio capability -> SystemStatus) rather than registration. Also CommCenter resets the data connection every 5 min (deactivated/detach activator).
Evidence: rdsp02d (218D689C) and rdsp04b (C2A1817F) 2026-12-05: oslogshow CommCenter+SpringBoard (logs/dsp04-cell/, local only), SB SystemStatus STStatusServer dumps; owner: unchanged since cellular moved into the kernel
