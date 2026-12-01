# How the Pixel 5 boots iOS

```
ABL (Google's bootloader, unlocked)
  -> boot image redfin-NAME.img     shim as the boot "kernel"; LZ4 XNU payload + Apple device tree inside;
                                     AVB hash footer, or ABL refuses it
       shim (shim/): acts as iBoot. Logs to UFS, sets the PON reason, builds the boot args and jumps to XNU
  -> XNU (xnu/src): every driver built in (display, GPU, touch, USB, UFS, RPMh, modem/IPA/QRTR, Wi-Fi, BT, audio DSP,
       sensors, cameras, ...)
  -> launchd and the iPhone X iOS 16.7.16 userland on userdata (HFS+), plus our files from phone/ (Metal, audio and
       camera driver, daemons, tools), installed by `state apply`
```

## Two ways an image runs

- **RAM boot (normal for tests):** `fastboot boot` of a test image. Nothing is written to the phone; the next power
  press boots the boot slot again. `pa boot NAME`, or `pa cycle` (below) which builds, boots and checks in one go.
- **The boot slot (the fallback):** holds the baseline image the owner flashed (`pa flashed` names it; now `rint01`).
  A power press or a reset boots it. New images are built on it by default. Flashing a new boot image needs the
  owner's approval for that one flash: the owner types `pa approve flash-boot NAME` in a terminal, then
  `pa flash-boot NAME` flashes, reboots into it and verifies it.

Never flash ABL, XBL, TZ, modem or any other firmware partition, never relock the bootloader, and keep the partition
backups intact.

## Back to stock Android

Google's factory image for redfin, final build `UP1A.231105.001.B2`: in the bootloader, `flash-all.sh` from the unpacked
zip flashes every partition and wipes userdata (about 5 minutes; don't unplug). Then restore the per-device partition
backups if anything was lost (persist, modemst1/2, fsg, fsc; made with `tools/redfin-backup.ps1`). Not yet done on this
phone; the same steps brought the Pixel 4 back ([history/RECOVERY-flame.md](history/RECOVERY-flame.md)).

## Images

- An image is a folder in the workspace (`$P/NAME/`): `redfin-NAME.img` + `.sha256`, `NAME.cmdline`, `README.txt`
  (base, kernel, KLOG_PA, whether the private camera overlay was in the kernel). Names start with `r`; only those boot.
- `pa mkimage NAME KDIR [BASE] [CMDLINE_FILE]` (tools/agent/mkimage.py, ~10 s) repacks BASE's image around the kernel
  in KDIR (`builds/xnu/...`): same shim, device tree and GPU firmware, boot args and AVB salt. `pa cycle` takes the
  flashed baseline as BASE.
- Boot args: the cmdline file's first line. At most 591 bytes (the shim's boot line is 608 and its last 16 hold the
  ramlog addresses), so there is little room for new boot args: prefer a `kern.sweet_*` sysctl with a default in the
  kernel.
- The baseline in use (image, base, kernel commit, kern.uuid, cmdline) is the `[boot]` table of
  [state/redfin.toml](../state/redfin.toml).

## Is the phone running what you think?

Every boot is checked by kern.uuid. `pa snap --short` prints the verdict first: `verified`, `NOT VERIFIED yet`,
`MISMATCH`, `NOT REBOOTED` or `UNEXPECTED`. Don't trust a boot that is not `verified`. On a mismatch after `pa boot`,
pa checks `fastboot getvar slot-unbootable:a`, sets slot a active again if needed and journals it (`pa log`).

## When it goes wrong

- The kernel resets into fastboot on its own: the phone agent saves a crash dump automatically (`pa crashdump list`,
  `pa crashdump show latest`). `pa crashdump --twrp` also reads the persistent console log from UFS through TWRP
  before the next iOS boot overwrites it.
- iOS up but stuck: `pa to-fastboot` resets into fastboot from the running kernel. The kernel never drops to fastboot
  by itself (battery, thermal or otherwise): that is a rule.
- TWRP (`twrp-3.7.0_11-0-redfin.img`, `pa boot-twrp`, `pa twrp-sh`) is for reading only: never mount userdata or
  metadata, never wipe, format or write a partition.

Older boot history: [docs/history/](history/) (`NOTES.md` has the ABL boot image rules found the hard way).
