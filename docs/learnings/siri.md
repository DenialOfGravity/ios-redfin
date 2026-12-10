# Learnings: siri

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn siri --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-09 08:47 · SYS-04/gemini · rsv05c (68A93C14) · observed
assistantd crash-loops with SIGABRT (NSInternalInconsistencyException: 'You can't enable dataclasses on child accounts') in -[ACAccount setEnabled:forDataclass:] called from aa_primaryAppleAccountWithCompletion: because appleid-construct created the primary com.apple.account.AppleAccount row in Accounts3.sqlite with ZPARENTACCOUNT pointing to com.apple.account.idms instead of NULL. Once launchd backs off assistantd (up to 1280 s), power-hold opens an empty SBAssistantWindow (SASRequestStateActive) without launching com.apple.siri, and the next short power press is consumed dismissing that invisible window. Siri UI itself (com.apple.siri) launches and renders on HakiosMetal with zero crashes.
Evidence: SYS-04 on rsv05c (68A93C14): assistantd .ips backtrace + Accounts.framework 0x1a1e67478/0x1a1e8fd7f disassembly + Accounts3.sqlite ZACCOUNT PK=26 (type 20 AppleAccount, ZPARENTACCOUNT=22 idms, ZOWNINGBUNDLEID=appleid-construct) + live pa key 0 1500/3500 oslog captures

### L2 · 2026-12-10 09:00 · local · rtr-0044 (DAD9B870) · observed
Siri on redfin: after the appleid-construct parent fix assistantd no longer crash-loops and the side-button hold opens the Siri UI, but the request stalls: ADSessionRemoteServer _continueAuthentication -> ADAuthenticator deviceAuthSession -> ADDeviceAuthenticationSessionV1 init blocks in a raw mach_msg (FairPlay SAP); ADCommandCenterQueue watchdog faults every 5 s. fairplayd.H2 is relaunched every 10 s from boot.
Evidence: rtr-0043/0044 pstack assistantd (base via findbase.py, objc map), oslog assistantd, klog exec fairplayd.H2
