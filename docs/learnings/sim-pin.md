# Learnings: sim-pin

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn sim-pin --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-11-30 23:31 · INT-01/claude · rint01 (11CF56F3) · observed
After a reboot the SIM needs its PIN. The PIN sheet (SIMSetupUIService) appears right after the first unlock, as on an iPhone; once closed it only comes back when something uses cellular (a call or SMS attempt), the native behaviour. Until the PIN is in, CommCenter is quiet, the kernel holds NAS indications ('holdnas ... no BSP activation') and polls the SIM identity every 5 s (EF 6f07 read failed, error 0x52). pa wake's 'frames moving' check swipes up from the bottom edge, which is the home gesture and closes the PIN sheet: don't pa wake/pa shot while the owner is about to enter the PIN.
Evidence: klog of rint01 2026-11-30: 1091.7 key 0 (pa wake), 1093.1 swipe, 1093.2 exec SIMSetupUIService, 1095.8 second swipe (sheet gone, owner report); 227 x 'EF 6f07 read failed (error 0x52)'; owner: an SMS attempt brought the sheet back, after the PIN SMS and calls worked
