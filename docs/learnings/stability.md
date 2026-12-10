# Learnings: stability

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn stability --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-03 22:11 · STR-05/claude · rstr03j (309DC146) · observed
First multi-hour untethered field test of rstr03j (STR FairPlay kernel, kern.sweet_fairplay=1): ~2h+ on battery, fully stable. 0 panics/CRASH/watchdog, no thermal throttle (47-50C), battery 4236->3976mV clean discharge then normal charge on re-plug, cellular modem (QMUX) active throughout with 0 err-fatal, Wi-Fi scanned while away and cleanly rejoined home AP (WPA 4-way ok) at return. USB-Ethernet needs re-attach after unplug (usbipd Persisted not Connected; pa attach after re-plug).
Evidence: logs/klog.txt t=3117..12413 on 2026-12-03; QMUX stats 531/1430 -> 2590/6013 frames; WLAN *** joined *** at t=11932; CHG30 unplugged t4310..plugged t12014

### L2 · 2026-12-10 21:26 · RES-03/mcp · rtr-0058 (2C04C766) · observed
rtr-0058 (main 5abdf18e) boot 1 of 2: CPUs 1 and 3 wedged in kernel_task (tid 243/295) with IRQs masked from ~46 s uptime (SWEET STALL stuck cpu mask 0xa, ping PENDING, CPUFREQ busy pinned 100 on silver 1/3); any syssleep request then spins forever in the sweet_boot_cpu_sleep wait for cpu_sleep_token. Second boot of the same image was clean; not seen in the 60 netlogs before. Check CPUFREQ busy / stuck cpu mask before blaming a sleep hang.
Evidence: netlog-20261210-211705.txt (wedge, IOCPUSleepKernel enter then nothing) vs netlog-20261210-212241.txt (clean)
