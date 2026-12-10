# TEL-10: VoLTE / Wi-Fi calling research

| | |
|---|---|
| State | paused |
| Owner | TEL-10/pi |
| Branch | `task/TEL-10` (worktree `~/wt/TEL-10`) |
| Priority | tier 4 of 4 (2026-11-26 ranking) |
| Category | Not implemented |
| Value / complexity | 2/5 / 5/5 |
| Estimate | 2 (research) agent-days |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | none |
| Kernel changes | commits on `task/TEL-10` in `xnu/src` |

## Read
- claude/redfin-modem-plan-2026-11-13.md

## Where it stands (2026-11-26; verify on the phone before relying on it)
Calls run circuit-switched. 3G networks are being switched off across Europe, so CS fallback goes to 2G or disappears; VoLTE matters long-term. On iPhones IMS runs on the AP (CommCenter's IMS stack); on the Pixel the modem's IMS stack is driven by Android's ims service.

## Goal
A research report: which side would run IMS (modem-side IMS via QMI IMSA/IMSS like Android, or Apple's AP-side stack), what carrier provisioning each needs, rough size. No code.

## Steps
1. Read the stock vendor ims config names (PF/Stock), QMI IMS services the modem exposes (from our QMI service list).
2. Check what CommCenter's IMS path expects from the baseband on an Intel/Qualcomm iPhone X.

## Done when
Report with a recommendation and size.

## Out of scope
Implementation.

## Result log
- 2026-12-10 02:15 TEL-10/pi [rtr-0025 (6606E940)]: starting desk research: VoLTE / Wi-Fi calling architecture (modem QMI IMS vs CommCenter AP-side IMS)

### Report: VoLTE & Wi-Fi Calling Architecture Research (2026-12-10)

#### 1. Architecture Choice: AP-Side IMS (Apple Native) vs Modem-Side IMS (Android QMI)

| Dimension | Option A: Apple AP-side IMS (`CommCenter` + `libIPTelephony.dylib`) | Option B: Modem-side IMS (Qualcomm `QMI IMSA`/`IMSS` like Android) |
|---|---|---|
| **iOS compatibility** | **Native.** Exact architecture used on Qualcomm Mav17 iPhone 8/X (`iOS 16.7` rootfs). | **Mismatch.** `CommCenter` has no Qualcomm Android `IMSA`/`IMSS` call-control backend; would require faking `QMI VOICE` (`0x09`) -> IMS translation in `sweet_qmux.c` or patching `CommCenter` (forbidden). |
| **Audio media path** | Runs in **`AVConference` (`AVCRTPAudioSession`)** over IP (`pdp_ipN` or `ipsec0`) -> normal CoreAudio (`Speaker`/`Codec`/BT), bypassing CS baseband voice DSP completely. | Requires modem-side IMS RTP + ADSP VoLTE vocoder topology (`VS`/`CVP` VoLTE session), which differs from our current CS voice bring-up. |
| **Wi-Fi Calling (VoWiFi)** | **Included natively** (`neagent` IKEv2 `ipsec0` tunnel to carrier ePDG -> `libIPTelephony.dylib` SIP -> `AVConference` RTP). | Requires re-implementing Android's `iwlan` / `cnd` / `imsdatadaemon` ePDG bridge into modem `IMSDCM`. |
| **Modem risk** | Low for VoWiFi (uses only `QMI UIM` AKA auth); moderate for VoLTE (need to prevent SM7250 modem's internal IMS stack from competing for the `ims` APN without touching `PDC`). | High (requires modem MBN/NV IMS provisioning via `PDC`, which is on `sweet_qmux.c`'s hard-floor blocklist). |

**Recommendation: Use Apple's native AP-side IMS stack (`CommCenter` + `libIPTelephony.dylib` + `AVConference`), starting with Wi-Fi Calling (VoWiFi) before VoLTE.**

#### 2. What Redfin Already Has vs What Is Needed (Verified in Code & iOS 16.7 DSC)

- **Already present on redfin:**
  1. **Full AP-side IMS stack in rootfs (`libIPTelephony.dylib` + `AVConference`):** Confirmed in iOS 16.7 DSC (`SipStack`, `SipRegistrationClient`, `ipsec-3gpp` support, `AVCRTPAudioSession`, `MediaSessionSRVCCHandover`). Apple-proprietary `QMI MAVIMS` (`0xe6`) is only a diagnostic SIP logger (`LegacyQMISipLogger:MAVIMS`) — non-fatal when absent.
  2. **Kernel IPsec / `PF_KEY` / `if_ipsec`:** `xnu/src/config/MASTER.arm64.sweet` **already builds `ipsec`, `ipsec_esp`, `if_ipsec.c`, and `bsd/netkey/keysock.c`** (`VPN = [ ipsec flow_divert necp content_filter ]`), covering both VoWiFi's `ipsec0` IKEv2 tunnel and VoLTE's `ipsec-3gpp` SIP SAs.
  3. **Multi-PDP cellular interfaces:** `sweet_pdp.c` + `sweet_ipa.c` already expose `pdp_ip0..pdp_ip7` with per-packet QMAP v5 mux IDs `1..8` (`TEL-07` will validate multi-PDP activation).
  4. **SIM AKA auth (`QMI UIM` `0x0b`):** Forwarded in `sweet_qmux.c` (`rules_o1`), allowing ISIM/USIM `UIM_AUTHENTICATE` needed for both VoWiFi IKEv2 EAP-AKA and VoLTE IMS AKA.
- **Gaps & carrier provisioning requirements:**
  1. **Carrier bundle & entitlement:** The SIM's iOS carrier bundle must advertise VoLTE/VoWiFi (`kCTCarrierEntitlementKeyVoLTE`, IMS APN, ePDG FQDN), and the carrier's entitlement server / IMS core must accept the device/SIM (never patch Apple binaries or carrier bundles if blocked — diagnose only).
  2. **VoLTE modem coordination (non-persistent):**
     - Ensure `NAS_GET_SYS_INFO` (`0x004d`) LTE `VoPS` (Voice over PS) capability TLVs pass cleanly through `sweet_qmux.c` to `CommCenter`.
     - Check whether SM7250's modem-internal IMS stack auto-attaches or conflicts with `CommCenter`'s `WDS` `ims` PDN; if so, disable modem-side IMS cleanly at runtime (or verify non-persistent `QMI IMSS` `0x12` settings) **without** touching `PDC` (`0x24`) or persistent NV (hard-floor protected).
     - Verify `QMI QOS` (`0x04`) dedicated-bearer (`QCI=1`) indications forward cleanly when `sweetbb & 0x10` + `kern.sweet_qmi_rules=1`.
  3. **SRVCC (LTE -> 2G/3G mid-call handover):** Optional follow-up; basic VoLTE works without SRVCC while on LTE coverage.

#### 3. Recommended Phased Plan & Rough Size Estimate

- **Phase 1 — Wi-Fi Calling (VoWiFi) (~3–5 agent-days):**
  - Lowest risk, zero modem MBN or multi-PDP dependency.
  - Validate carrier entitlement + `UIM` AKA auth + `neagent` IKEv2 `ipsec0` tunnel over `en0` + `libIPTelephony.dylib` SIP registration + `AVConference` two-way audio call. Proves Apple's entire AP-side IMS + IPsec + RTP stack on redfin.
- **Phase 2 — VoLTE over `pdp_ip1` (`ims` APN) (~5–10 agent-days, sequenced after `TEL-07` multi-PDP validation):**
  - Verify `NAS` LTE `VoPS` reporting, concurrent `pdp_ip0` (internet) + `pdp_ip1` (`ims`, IPv6) QMAP v5 muxing, `ipsec-3gpp` `PF_KEY` SIP SAs, modem-IMS non-interference, `QOS` QCI=1 bearer forwarding, and `AVConference` VoLTE call audio.
- **Total estimate (both VoWiFi + VoLTE):** ~8–15 agent-days (heavily dependent on carrier entitlement & whether the stock SM7250 modem firmware allows AP-owned `ims` PDN without MBN conflict).
- 2026-12-10 02:17 TEL-10/pi [rtr-0025 (6606E940)]: Research report complete (closing as done; implementation out of scope): Recommend Apple's native AP-side IMS stack (CommCenter + libIPTelephony.dylib + AVConference + XNU ipsec/if_ipsec, all already built in rootfs/MASTER.arm64.sweet), NOT modem-side QMI IMSA/IMSS. Suggest phased bring-up: (1) Wi-Fi Calling first (3-5d: UIM AKA + neagent IKEv2 ipsec0 over en0 + AVConference RTP, zero modem MBN/multi-PDP risk); (2) VoLTE second (5-10d after TEL-07 multi-PDP: NAS VoPS + pdp_ip1 ims APN + ipsec-3gpp PF_KEY + QOS QCI=1 + ensuring stock SM7250 modem IMS doesn't collide with WDS ims PDN).
- 2026-12-10 09:42 owner-sync/pi [rtr-0046 (32F582F7)]: Owner update (2026-12-10): carrier supports VoLTE & Wi-Fi Calling, but phone is currently roaming so not testable yet. Holding (paused) rather than No-Go; will open VoWiFi-first implementation task once back on home network.
