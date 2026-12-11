# Learnings: stability

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn stability --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-03 22:11 · STR-05/claude · rstr03j (309DC146) · observed
First multi-hour untethered field test of rstr03j (STR FairPlay kernel, kern.sweet_fairplay=1): ~2h+ on battery, fully stable. 0 panics/CRASH/watchdog, no thermal throttle (47-50C), battery 4236->3976mV clean discharge then normal charge on re-plug, cellular modem (QMUX) active throughout with 0 err-fatal, Wi-Fi scanned while away and cleanly rejoined home AP (WPA 4-way ok) at return. USB-Ethernet needs re-attach after unplug (usbipd Persisted not Connected; pa attach after re-plug).
Evidence: logs/klog.txt t=3117..12413 on 2026-12-03; QMUX stats 531/1430 -> 2590/6013 frames; WLAN *** joined *** at t=11932; CHG30 unplugged t4310..plugged t12014

### L2 · 2026-12-10 21:26 · RES-03/mcp · rtr-0058 (2C04C766) · observed
rtr-0058 (main 5abdf18e) boot 1 of 2: CPUs 1 and 3 wedged in kernel_task (tid 243/295) with IRQs masked from ~46 s uptime (SWEET STALL stuck cpu mask 0xa, ping PENDING, CPUFREQ busy pinned 100 on silver 1/3); any syssleep request then spins forever in the sweet_boot_cpu_sleep wait for cpu_sleep_token. Second boot of the same image was clean; not seen in the 60 netlogs before. Check CPUFREQ busy / stuck cpu mask before blaming a sleep hang.
Evidence: netlog-20261210-211705.txt (wedge, IOCPUSleepKernel enter then nothing) vs netlog-20261210-212241.txt (clean)

### L3 · 2026-12-10 23:39 · local · rtr-0059 (4D17DEEE) · observed
After any AP system sleep (kern.sweet_syssleep 3 + sweet_syssleep_now; PWR-09/PWR-11 tests) iOS rotation renders stale/half-old frames (Messages blank/white, layout one orientation behind, keyboard misplaced) until reboot; backboardd restart does not heal it. Fresh boots of rtr-0020..0059 rotate cleanly; HakiosMetal (DSP-15, GPU-27, GPU-26 builds) and HM_ROT_DIRECT/HM_CA_B3A8/kern.sweet_spu make no difference. Reboot after syssleep tests before handing the phone back.
Evidence: rotation triage 2026-12-10 22:00-23:40, logs/shots/y2,y3 (after syssleep) vs b59l/b59q (fresh rtr-0059)
- CONTRADICTED 2026-12-11 11:07 by PWR-12/claude on rpw12a (5B57F542): fixed by PWR-12 (kern.sweet_vsync_cont 1, merged ed61de74): rotation renders right after Mode 1/3 syssleeps without a reboot; the cause was the clock of the vsync host time (see display learning)

### L4 · 2026-12-11 00:04 · PWR-12/claude · rtr-0059 (4D17DEEE) · observed
On a boot with CPUs wedged in kernel_task (SWEET STALL stuck cpu mask, CPUFREQ busy pinned 100), the kernel command server (udp 5141) blocks after a pa wake (p disp on, last CMD line swipe at 944 s), so reboot/hardreboot pokes never run; sweetctl reboot then hangs in Killing all processes (launchd WAITING_ON_SERVICES, sshd gone). Only a hands-on reset recovers. Check pa klog --grep "stuck cpu mask" right after boot and reboot via flame-cmd before touching the UI.
Evidence: rtr-0059 boot 12-10 23:39: STALL stuck cpu mask at 70 s (cpu3 tid 295, cpu5 tid 243); CMD silent after 944.367; sweetctl reboot at 1444 s stuck; logs/klog.txt
