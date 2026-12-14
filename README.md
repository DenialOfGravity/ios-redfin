# ios-redfin

**Apple's iOS 16 running on a Google Pixel 5.**

A port of [ios-sweet](https://github.com/dipa-studio/ios-sweet) to the Pixel 5 (`redfin`, Qualcomm SM7250 /
Snapdragon 765G, Adreno 620). This repository is a fork of [ios-flame](https://github.com/NWylynko/ios-flame) (the
Pixel 4 port), by way of its [sunfish branch](https://github.com/Yofuness/ios-flame/tree/sunfish). Apple's
open-source XNU kernel (xnu-8796, the iOS 16 generation) with the port's drivers runs the **unmodified iOS 16.7.16
(20H392) userland of the iPhone X**. The phone boots from Google's own bootloader; no firmware is modified, and the
iOS root lives in the `userdata` partition.

> Experimental port, not a daily-driver phone OS. Core hardware support is now **feature complete** and the port is
> in its bug-fixing and stability phase, but it **erases Android's user data**, Apple's security model is mostly
> switched off (permissive AMFI and sandbox, stub keystore, no SEP/FairPlay), and rough edges remain. Do not put
> anything personal on it.

## Current status

Core hardware bring-up is **feature complete** (19 of 27 subsystems marked `works`, 6 `partial`, and 2 out-of-scope
security/DRM items `missing`): remaining work is focused on bug fixes, power/sleep validation, and stability rather
than major new bring-up.

Full subsystem-by-subsystem breakdown: [docs/devices/redfin.md](docs/devices/redfin.md) (generated from
[devices/redfin/device.conf](devices/redfin/device.conf)).

| Area | State | Highlights |
|---|---|---|
| **Display & UI** | Works | 90 Hz OLED (`1080×2340` DSC panel), multi-layer Source Split scanout + DPU destination scalers, selectable Display Zoom & hardware rounded corners (`SweetControl.app`), hardware `AppleM2ScalerCSCDriver` writeback scaler/CSC, 10-bit HDR10 P010 & `w30r` extended-range scanout with PP dithering & per-layer EDR headroom, direct rotated rasterization, brightness, Auto-Brightness, Night Shift, gamma-domain True Tone, clean sleep/wake transitions |
| **GPU** | Works | Native Metal on Adreno 620 (`HakiosMetal`, `SweetMetal2`/Turnip fallback) with GMEM/LRZ binning, UBWC offscreen & memoryless compression, purgeable memory & background pool trim, zero-copy SMMU buffers, native in-place NV12/P010 YCbCr sampling, CoreML/Vision/Espresso GPU inference, PencilKit XR10 drawing, AMP P-cluster UI binding, and GMU slumber + GX/CX collapse on sleep |
| **Video** | Works | In-kernel Qualcomm Venus (`SweetVenus`, `venusd` retired) hardware decode (H.264, HEVC Main & 10-bit HDR10 Main10, zero-copy) and native VideoToolbox hardware encode (`ExampleIPB.videoencoder`) |
| **Audio & Haptics** | Works | Native in-kernel `IOAudio2Device` (`SweetAudio2`) driving dual Cirrus Logic CS35L41 speakers (tuned, opt-in Halo DSP), ADSP microphones, earpiece call route & Baseband Voice, in-kernel ADSP FastRPC (`fastrpcd` retired), TI DRV2624 haptics |
| **Wi-Fi, USB & GPS** | Works | In-kernel Wi-Fi (WCN3990, 2.4/5 GHz, IRQ RX + STA power save, Personal Hotspot SoftAP over `ap1` with WPA2-PSK NAT; AWDL/AirDrop unsupported on stock FW), USB 3.0 SuperSpeed (5 Gbps) cold-boot QMP PHY + USB 2.0 HS CDC Ethernet & live kernel log, in-kernel GNSS/GPS (`locationd` 1 Hz 3D fixes + XTRA) |
| **Bluetooth** | Works | In-kernel WCN3998 over native Skywalk transport (`com.apple.uart.sk.bluetooth`): scan, pairing, BLE, A2DP audio, two-way HFP call audio (in-kernel mSBC/CVSD over HCI SCO with post-call A2DP resume), and native `IOHIDUserDevice` for BT keyboards, mice, and game controllers |
| **Biometrics, Memory & Storage** | Works | In-kernel Touch ID (`QSEECOM` + FPC TA engine, ~0 idle wakeups), HFS+ root on `userdata` (`PROTECTION_CLASS_D` clean file-backed mmap), ~7.0 GB usable RAM (+220 MB reclaimed), ARMv8.2 LSE kernel, CPU DVFS + BCL throttling, TSENS thermal, flash torch |
| **Cellular** | Partial | Unmodified Apple `CommCenter` (`CS_VALID=1`, real ABM BHI/Sahara boot) + in-kernel QMI/MPSS/IPA/QRTR: SIM PIN, registration, signal bars & 4G indicator, two-way voice calls, SMS, LTE data, Personal Hotspot tethering, Visual Voicemail (MMS & 5G NR/VoLTE remaining) |
| **Camera** | Partial | Rear IMX363 (12 MP stills, 4K30 & 1080p60 video, Time-lapse), front IMX355, and ultra-wide IMX481 streaming; flash strobe & 50 Hz anti-banding; EEPROM-calibrated AF + SOF group-hold 3A + 3×3 parabolic directional AF; in-kernel Titan 175 ICP A5 + live IFE→IPE M3 hardware IQ pipeline (optional private overlay for vendor-derived register tables) |
| **Sensors, Power & NFC** | Partial | Accel/gyro/baro/prox/ALS/orientation + `AppleSPUTimesync` & ADSP SEE FIFO batching (compass & call proximity remaining); calibrated 4000 mAh battery gauge, Type-C charging up to 2 A via PM7250B SMB5 (no USB-PD 9V); RPMh sleep votes, OLED sleep blank & AP system sleep behind `kern.sweet_syssleep` (final validation pending); NFC reaches `Hardware available` (tag test & >8 B writes remaining) |
| **Security & DRM** | Missing | No SEP/Titan M hardware keychain, FairPlay DRM, Apple Pay, or native App Store sign-in (out of scope for the public repo) |

## Where to look

| Question | Answer |
|---|---|
| What works on the phone? | [docs/devices/redfin.md](docs/devices/redfin.md) (generated from `devices/redfin/device.conf`) |
| What is being worked on? | [tasks/INDEX.md](tasks/INDEX.md), one file per task in `tasks/` |
| How does it boot, and how do I get back? | [docs/boot.md](docs/boot.md) |
| How do I build and test a change? | [docs/build-and-test.md](docs/build-and-test.md) |
| Which tools exist? | [docs/tools.md](docs/tools.md) (generated) |
| Rules for anyone working on it (people and agents) | [AGENTS.md](AGENTS.md) |
| What is installed on the phone, exactly? | [state/redfin.toml](state/redfin.toml) ([state/README.md](state/README.md)) |
| All docs | [docs/README.md](docs/README.md); history in [docs/history/](docs/history/) |

## Repository

| Path | What |
|---|---|
| `xnu/src/` | The kernel: Apple's XNU with every port change as a git commit ([REDFIN.md](xnu/src/REDFIN.md)). `xnu/patches/` is the frozen patch series it was made from |
| `shim/` | The bare-metal shim the bootloader boots; it acts as iBoot |
| `phone/` | Code that runs in iOS: `hmetal/` (native Metal on Adreno), `metal2/` + `turnip/` (the fallback Metal), `audio/` (`RedwoodAudio.driver`: camera & fallback audio HAL), `video/`, `fpc/` (Touch ID fallback), `sensors/`, `sweetctl/`, `tools/` |
| `tools/agent/` | `pa` (drives the phone), `ctx` (reads the code), `state` (installs on the phone), task tracking, `secret-scan.py`, sweetmon |
| `tools/hooks/` | Git hooks (`git config core.hooksPath tools/hooks`): blocks secrets, PII, Apple plists, and private overlays before push |
| `tools/mcp/` | The MCP server that gives web and desktop MCP clients the same tools |
| `tools/` | Image, device tree, root image, install and analysis scripts; `tools/legacy/` holds the older ports' scripts |
| `devices/redfin/` | Device facts and the subsystem status list |
| `state/` | The phone's configuration in git |
| `tasks/` | The task tracker |
| `docs/` | Current docs, learnings, history |
| `.github/workflows/` | CI builds (macOS runners); local builds in WSL need no Mac (`tools/agent/localbuild/`) |

`main` is the verified, integrated state. Work happens on `task/<ID>` branches and merges into `main` once tested on
the phone ([AGENTS.md](AGENTS.md)).

### Local workspace setup

Enable the repo hooks once per clone and configure your local data directory (`$PF`) and optional phone Wi-Fi IP outside
git in `~/.config/ios-redfin/env`:

```sh
git config core.hooksPath tools/hooks
mkdir -p ~/.config/ios-redfin
cat > ~/.config/ios-redfin/env <<'EOF'
PF=/path/to/your/ios-redfin-data
WIFI_HOST=<optional-phone-lan-ip>
EOF
```

## Not in git: what you need to get yourself

None of these can be shared: they are Apple's or Google's/Qualcomm's files, or data from your own phone.

- **The phone**: a Pixel 5 (`redfin`) with the bootloader unlocked, on the final Android 14 build
  `UP1A.231105.001.B2`. Keep Google's factory image. Back up the per-device partitions first (persist, modemst1/2,
  fsg, fsc, ...; `tools/redfin-backup.ps1`): they hold your IMEI and calibration data, so keep them private.
- **Boot image tools**: AOSP `mkbootimg` and `avbtool.py` (vendored copies in `tools/agent/vendor/`), and the stock DTB
  from the factory image's `boot.img`.
- **TWRP** for redfin (3.7.0_11-0). It writes the root image and reads logs back.
- **The iOS root**: the iPhone X iOS 16.7.16 (20H392) IPSW. `tools/remotezip.py` fetches single files from Apple's
  CDN. Build and write the HFS+ image with `tools/redfin-mkroot-wsl.sh` and `tools/redfin-install-root-wsl.sh`, then
  `tools/sweet-root-tweaks.py`.
- **Firmware** from the factory image's `vendor.img` (kept under `/private/var/local/fw` on the phone, never committed):
  - GPU: `a650_gmu.bin`, `a650_sqe.fw` and `a620_zap.mdt`/`.bNN` (put into the device tree by `mkpayload.py --gpufw`).
  - Video codec: `venus.mdt`/`.bNN` (`venus/`).
  - Audio DSP & speaker amps: `adsp.*`, `cs35l41-revB*-dsp1-spk-prot.{wmfw,bin}`, `R-cs35l41-revB*-dsp1-spk-prot.bin`,
    and the sensor files for the in-kernel ADSP FastRPC listener (`tools/redfin-install-hexagon-wsl.sh`).
  - Wi-Fi and modem firmware plus your own modemst/fsg images (`tools/redfin-install-wifi-wsl.sh`).
  - Bluetooth: `crbtfw32.tlv`, `crnv32.bin`.
  - Cameras: `CAMERA_ICP.elf` and register tables made from the vendor camera module files with `tools/redfin-camtab.py`
    (optional private camera kernel overlays live locally in `$PF/private/camera/`).

## Credits

Built on ios-sweet by dipa-studio and ios-flame (and its sunfish branch), with sound, haptics and camera code from
HackiOS, Wi-Fi from ios-topaz and HackiOS, Metal from UniXNU, metal2vulkan and Mesa, `fastrpcd` from hexagonrpcd,
and Bluetooth transport findings from ios-asteroids. Licences and details in [CREDITS.md](CREDITS.md).
