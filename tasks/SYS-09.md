# SYS-09: USB 3.x SuperSpeed gadget (DWC3 SS + QMP PHY)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-09` (worktree `~/wt/SYS-09`) |
| Priority | - |
| Value / complexity | ?/5 / ?/5 |
| Phone use | none / light / heavy |
| Owner needed | no |
| Depends on | nothing |
| Related | - |
| Kernel changes | commits on `task/SYS-09` in `xnu/src` |

## Problem

(what is wrong or missing, with the evidence)

## Goal

## Steps

1. 

## Done when

## Stop and report if

## Result log
- 2026-12-09 09:40 SYS-09/gemini [rsys09a (54B96179)]: merged to main: USB 3.0 SuperSpeed (5 Gbps) CDC-ECM gadget in sweet_usb.c (DCFG DEVSPD=4 with automatic HW HS fallback, bcdUSB=0x0300/bMaxPacketSize0=9, 22-byte BOS descriptor, 98-byte SS config descriptor with 6-byte SS Endpoint Companions, 1024 B bulk MPS + bMaxBurst=3, EP0 MPS=512 at SS including 512 B-aligned OUT TRB for SET_SEL, SET_SEL/SET_ISOCH_DELAY support, and kern.sweet_usb_ss=1 RW toggle). Verified on rsys09a (kern.uuid 54B96179-3476-3B18-8A14-2D53B049F484): Windows BUSID 1-3, WSL sysfs speed=5000M version=3.00 bMaxPacketSize0=9, kern.sweet_usb_state spd=SS lnk=U0/L0, usb rtt 0.9 ms, 16 MiB SSH transfer 19 MB/s, live bidirectional SS<->HS switching via kern.sweet_usb_ss + kern.sweet_usb_reattach (reatt=3, stuck=0, panic=0, metal all on hm). Cold boots continue to use HS UTMI fallback cleanly until QMP SS PHY init table from redfin DT is added.
