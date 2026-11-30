# NET-02: Wi-Fi robustness on the kernel driver (scan stall, firmware reset, 5 GHz)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/NET-02` (worktree `~/wt/NET-02`) |
| Priority | tier 2 of 4 (2026-11-26 ranking) |
| Category | Implemented, not finished/validated |
| Value / complexity | 4/5 / 3/5 |
| Estimate | 2-3 agent-days |
| Phone use | heavy |
| Owner needed | no |
| Depends on | nothing |
| Overlaps (coordinate) | NET-03, TEL-08 |
| Earlier work | in main (xnu/src): patch 1560 |
| Kernel changes | commits on `task/NET-02` in `xnu/src` (no patch numbers any more) |

## Read
- claude/redfin-later-list.md (Wi-Fi scan stall)
- ctx patches 1308

## Where it stands (2026-11-26; verify on the phone before relying on it)
Wi-Fi now runs in the kernel (1308 sweet_wlan; wland exits early). Auto-join works (wifi_sig 35 compiled in). Old issue from wland days: a scan that never finishes leaves wifid with 0 networks until reboot; no Wi-Fi-only firmware reset path (the modem shares the processor: WLAN firmware on the WCN3990 + WLAN control via the modem's QMI WLFW). 5 GHz never checked.

## Goal
The kernel driver detects a stuck scan / dead WMI and recovers Wi-Fi alone (no reboot, cell untouched); 5 GHz join confirmed.

## Steps
1. Add watchdogs in sweet_wlan: scan completion timeout, WMI command timeout, CE stall. Recovery: WLFW mode off/on (QMI WLFW_WLAN_MODE) + re-download BDF/cal + re-attach en0, without touching MPSS.
2. Test the recovery by forcing it (sysctl kick) 5 times; cell data stays up (tiny check) each time.
3. 5 GHz: check band of current join; join a 5 GHz SSID if available (owner).

## Done when
Forced recovery x5 OK, Wi-Fi back <15 s each time, cell unaffected.

## Stop and report if
If WLAN mode off/on crashes MPSS: stop, report (TEL-01 territory).

## Out of scope
Power save (NET-03).

## Result log

- 2026-11-29 23:00 migration: the report below moved here from agent/briefs/2026-11-26/results/NET-02.md

### Report


- **Outcome**: done — **5/5 forced Wi-Fi-only recoveries** (`WLFW_WLAN_MODE` OFF → ON) rejoined in **3.65–7.30 s** (`4.84–8.92 s` end-to-end Wi-Fi IP ping) with **MPSS / cellular completely untouched** (`link state 2, ups 1, reinits 1`, `panic 0`, `tx fail 0`); 5 GHz connection confirmed by owner.

#### Changes
- **Branch / commit**: `wq/NET-02` (local only, from `int-1129-p1` @ `73e73f4708`), commit `cf842cc06fd68c72c64a8d7d014a7739fac8b3a0`.
- **Bundle**: `agent/stage/wq-NET-02.bundle`
- **Kernel patch**: `xnu/patches/1560-redfin-wlan-recovery-watchdog.patch` (`bsd/dev/sweet_wlan.c`)
  - **Watchdogs:**
    - **Scan completion timeout (`> 20 s`):** Clears `scanning`, finishes any pending `wifid` scan request so `wifid` never stalls with 0 networks, and triggers full Wi-Fi-only recovery after 2 consecutive scan timeouts.
    - **HTC / WMI watchdog:** Triggers recovery on HTC READY timeout (`> 5 s`), WMI READY timeout (`> 10 s`), or WMI credit queue stall (`> 10 s`).
    - **CE TX ring watchdog:** Triggers recovery if `ce_send()` stays ring-full for `> 15 s`.
  - **Wi-Fi-only recovery (`WLFW_WLAN_MODE` OFF → ON):**
    - Queues link-down to `en0`, completes pending scan/join events, sends `WLFW_WLAN_MODE` OFF (`mode = 4`) over QRTR without touching MPSS or power rails, waits `100 ms`, rewinds the 16 MB DMA bump pool (`pool_next = POOL_PA`) and resets host CE/HTC/WMI/HTT/STA/scan state (`wlfw_reset_state_soft()`, keeping `wlfw_up` and `en0` hello intact), then lets `sweet_wlan_thread()` re-run `wlfw_start()` + `ce_start()` and `wifid` auto-rejoin.
    - Rate-limited to at most once per `5 s` for automatic watchdogs; bypassable via sysctl force.
  - **Sysctl & telemetry:**
    - `kern.sweet_wlan_recover` (RW int): read returns total recovery count; write `1` forces a Wi-Fi-only recovery.
    - `kern.sweet_wlan_stats`: appends `| rec <N> wd <scan>/<wmi>/<ce>`.
- **Build / image**: `builds/xnu/wq_NET-02-cf842cc06f` (`ISA check ok`, sha256 `f6f87a34...`), `rnet02/redfin-rnet02.img` (base `rint1129p1c`, sha256 `f5c42d09...`, `kern.uuid 463DE380-7D34-3AD4-A587-C39F153652A7`).

#### Verification (`rnet02`, RAM-booted over USB Ethernet `192.168.7.2`)
- **5 GHz:** Owner confirmed phone is already associated on 5 GHz (`scan_freqs[]` covers `5180–5825 MHz`; `bss 52–55`, `HT 1 QoS 1 RSN 1`).
- **5/5 forced Wi-Fi-only recoveries (`sweetctl set kern.sweet_wlan_recover 1`):**
  1. **#1:** `134.067 s` → `wlfw: mode OFF -> rc 0` (`+61 ms`) → `mission mode on` (`+211 ms`) → `*** joined ***` at `141.038 s` (**6.97 s**); MPSS `link state 2 (ups 1, reinits 1)`.
  2. **#2:** `158.569 s` → `*** joined ***` at `165.867 s` (**7.30 s**; Wi-Fi IP `<PHONE_WIFI_IP>` ping **8.92 s**); MPSS `ups 1, reinits 1`.
  3. **#3:** `169.629 s` → `*** joined ***` at `173.277 s` (**3.65 s**; Wi-Fi IP ping **4.84 s**); MPSS `ups 1, reinits 1`.
  4. **#4:** `176.666 s` → `*** joined ***` at `180.317 s` (**3.65 s**; Wi-Fi IP ping **8.64 s**); MPSS `ups 1, reinits 1`.
  5. **#5:** `186.767 s` → `*** joined ***` at `193.749 s` (**6.98 s**; Wi-Fi IP ping **8.23 s**); MPSS `ups 1, reinits 1`.
- **Final counters after 5 recoveries:**
  - `kern.sweet_wlan_recover`: `5`
  - `kern.sweet_wlan_stats`: `state 5 ht 1 qos 1 bss 55 scans 13 | tx 8162/8160 fail 0 rx 12359 msdus 12377 | rec 5 wd 0/0/0`
  - `kern.sweet_bb_state`: `link state 2 (ups 1, reinits 1)` (0 modem restarts)
  - `kern.sweet_pdp_stats`: `pdp on 1 created 1 hook set` (PDP interfaces intact)
  - `klog`: `panic 0`

#### Leftovers on the Phone
- Currently running `rnet02` (RAM-only test image; `boot_a` still holds promoted `rint1129p1c`). No phone files modified.
- **NEEDS GEMINI**: none.
- **OWNER ACTION**: Optional — promote `rnet02` (and optionally flash `boot_a`), or keep batching into the next integration image.
