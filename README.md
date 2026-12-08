# ios-redfin

**Apple's iOS 16 running on a Google Pixel 5.**

A port of [ios-sweet](https://github.com/dipa-studio/ios-sweet) to the Pixel 5 (`redfin`, Qualcomm SM7250 /
Snapdragon 765G, Adreno 620). This repository is a fork of [ios-flame](https://github.com/NWylynko/ios-flame) (the
Pixel 4 port), by way of its [sunfish branch](https://github.com/Yofuness/ios-flame/tree/sunfish). Apple's
open-source XNU kernel (xnu-8796, the iOS 16 generation) with the port's drivers runs the **unmodified iOS 16.7.16
(20H392) userland of the iPhone X**. The phone boots from Google's own bootloader; no firmware is modified, and the
iOS root lives in the `userdata` partition.

> Experimental bring-up, not a usable phone OS. It **erases Android's user data**, Apple's security model is mostly
> switched off (permissive AMFI and sandbox, stub keystore), and many parts are missing. Do not put anything
> personal on it.

## Current status

Full subsystem-by-subsystem breakdown: [docs/devices/redfin.md](docs/devices/redfin.md) (generated from
[devices/redfin/device.conf](devices/redfin/device.conf)).

| Area | State | Highlights |
|---|---|---|
| **Display & UI** | Works | 90 Hz OLED (`1080×2340` DSC panel), multi-layer Source Split scanout + DPU destination scalers, hardware `AppleM2ScalerCSCDriver` writeback scaler/CSC, 10-bit HDR10 P010 & `w30r` extended-range scanout with PP dithering, brightness, Auto-Brightness, Night Shift, True Tone |
| **GPU** | Works | Native Metal on Adreno 620 (`HakiosMetal`, `SweetMetal2`/Turnip fallback) with GMEM binning, memoryless UBWC, purgeable memory, P010/XR GPU decode, and GMU slumber + GX/CX collapse on sleep |
| **Video** | Works | In-kernel Qualcomm Venus (`SweetVenus`) hardware decode (H.264, HEVC Main & 10-bit HDR10 Main10) and VideoToolbox hardware encode |
| **Audio & Haptics** | Works | Dual Cirrus Logic CS35L41 speakers (opt-in Halo DSP), ADSP microphones (`RedwoodAudio.driver`), TI DRV2624 haptics |
| **Networking & GPS** | Works | In-kernel Wi-Fi (WCN3990, 2.4/5 GHz), in-kernel GNSS/GPS (`locationd` 1 Hz 3D fixes + XTRA), USB CDC Ethernet & live kernel log |
| **Biometrics & Storage** | Works | Touch ID unlock/matching (`fpc` + `biometrickitd`), HFS+ root on `userdata` (APFS-compatible mountroot), CPU DVFS, TSENS thermal, flash torch |
| **Cellular** | Partial | Unmodified Apple `CommCenter` (`CS_VALID=1`, BHI/Sahara) + in-kernel QMI/MPSS/IPA: SIM PIN, registration, signal bars & 4G indicator, two-way voice calls, SMS, LTE data, Visual Voicemail (MMS & 5G NR pending) |
| **Bluetooth** | Partial | In-kernel WCN3998: scan, pairing, A2DP audio (HFP call audio pending) |
| **Camera** | Partial | Rear IMX363 (12 MP stills, 1080p60) & front IMX355 via `RedwoodAudio.driver`; in-kernel Titan 175 ICP A5 back-end plumbing (optional private overlay for vendor-derived ISP/IPE paths) |
| **Sensors, Power & NFC** | Partial | Accel/baro/prox/ALS/orientation work (gyro/compass & call proximity in progress); RPMh sleep votes & OLED sleep blank (no deep AP sleep yet); USB charging up to 900 mA; NFC reaches `Hardware available` |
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
| `phone/` | Code that runs in iOS: `hmetal/` (native Metal on Adreno), `metal2/` + `turnip/` (the fallback Metal), `audio/` (RedwoodAudio.driver: sound, haptics, camera), `video/`, `fpc/` (Touch ID), `sensors/`, `sweetctl/`, `tools/` |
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
    and the sensor files for `fastrpcd` (`tools/redfin-install-hexagon-wsl.sh`).
  - Wi-Fi and modem firmware plus your own modemst/fsg images (`tools/redfin-install-wifi-wsl.sh`).
  - Bluetooth: `crbtfw32.tlv`, `crnv32.bin`.
  - Cameras: `CAMERA_ICP.elf` and register tables made from the vendor camera module files with `tools/redfin-camtab.py`
    (optional private camera kernel overlays live locally in `$PF/private/camera/`).

## Credits

Built on ios-sweet by dipa-studio and ios-flame (and its sunfish branch), with sound, haptics and camera code from
HackiOS, Wi-Fi from ios-topaz and HackiOS, Metal from UniXNU, metal2vulkan and Mesa, `fastrpcd` from hexagonrpcd,
and Bluetooth transport findings from ios-asteroids. Licences and details in [CREDITS.md](CREDITS.md).
