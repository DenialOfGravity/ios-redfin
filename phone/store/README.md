# Native App Store Building Blocks & Setup Guide (`ios-redfin`)

This directory contains the open-source userspace shims, wrappers, and build/deploy scripts for running stock iOS 16.7.16 `AppStore.app`, `accountsd`, and `appstored` on Pixel 5 (`ios-redfin`).

**No Apple binaries, FairPlay DRM loaders/decryptors, keys, credentials, or logs are included in this repository.** Users supply their own iOS/macOS system images, third-party open-source tools, and Apple ID credentials locally.

---

## 1. Included Building Blocks

- **`sapd/libmescal.m`** — `DYLD_INSERT_LIBRARIES` shim for `accountsd` and `appstored`:
  - Proxies Mescal (SAP) signing (`AMSMescalSession`, `AMSMescalFairPlay`, `SSVFairPlaySAPSession`) to a local loopback `sapd` daemon (`http://127.0.0.1:8099/sign`).
  - Standardizes `User-Agent` across `MZAuth`, `pd.itunes`, `entitlements.itunes`, and `buyProduct` / `volumeStoreDownloadProduct` so Apple's `X-Token` UA binding matches across all endpoints, and normalizes `,32` -> `,29` storefronts.
  - Rewrites `STDRDL` `buyProduct` to `MZFinance.woa/wa/volumeStoreDownloadProduct` (forwarding `appExtVrsId` when present), retries transient `failureType=5002` responses with short backoff, auto-triggers download on one-tap `STDQ` `status=0` empty `songList`, and resolves the newest iOS 16.7.16-compatible `externalVersionId` via HTTP `Range` + `zlib` inspection of `Payload/<App>.app/Info.plist`.
  - Downgrades `akpu`/ACL keychain accessibility on no-passcode devices and disables APSR reverse-push tunneling on `buyProduct`.
- **`sapd/sapd-wrap.c`** — Root wrapper installed at `/var/local/sapd/sapd-ios` that raises its own active/inactive jetsam memory limit to 256 MB via `memorystatus_control` (iOS `launchd` defaults unlabeled daemons to `InactiveHard 6 MB`) before execing `/var/local/sapd/sapd-ios.real`.
- **`sapd/accountsd-wrap-mescal.m` & `sapd/appstored-wrap-mescal.m`** — Lightweight wrappers injecting `/var/local/sapd/libmescal.dylib` into `accountsd` and `appstored.real`.
- **`sapd/openapp-env.m` & `sapd/openapp-env.ent`** — Helper to launch an app bundle with custom environment variables.
- **`sapd/build-ios.sh`, `patch-hwid.py`, `patch-seek.py`, `stage-phone.sh`, `deploy.sh`** — Cross-compilation and on-device deployment scripts.
- **`../boot/org.iosonpixel.sapd.plist`** — Persistent `RunAtLoad` / `KeepAlive` LaunchDaemon definition for `/System/Library/xpc/launchd.plist`.

---

## 2. Building & Deploying the Mescal / `appstored` Shim

1. **Build `sapd-ios` from upstream open-source `OneiOS` (`tools/sapd`):**
   - Clone upstream `OneiOS` into `$HOME/redfin-build/work/sapd/OneiOS-sapd` (or set `SAPD_SRC`), apply `sapd/patch-hwid.py` and `sapd/patch-seek.py` for iOS arm64 compatibility, and run `sapd/build-ios.sh` to cross-compile `sapd-ios` and `libmescal.dylib`.
2. **Supply your own macOS CoreFP/Commerce assets** locally (never commit them):
   - Place your extracted `CommerceCore`, `CommerceKit`, `CoreFP`, and `CoreFP.icxs` under `$HOME/redfin-build/work/sapd/out/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/`.
3. **Stage persistently to `/var/local/sapd/` on the phone:**
   - Run `sapd/stage-phone.sh` to upload `sapd-ios.real`, `libmescal.dylib`, and your local assets to persistent `/var/local/sapd/` (not `/var/local/scratch/`, which is cleared on reboot).
   - Build and install `sapd/sapd-wrap.c` at `/var/local/sapd/sapd-ios`, `sapd/accountsd-wrap-mescal.m` at `/var/local/accountsd_wrap`, and `sapd/appstored-wrap-mescal.m` at `/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstored` (moving stock `appstored` to `appstored.real`).
   - Register `phone/boot/org.iosonpixel.sapd.plist` in the phone's `/System/Library/xpc/launchd.plist` using `tools/launchd-add-job.py`.
4. **Update `libmescal.dylib` after edits:**
   - Run `sapd/deploy.sh` to rebuild, atomically swap `/var/local/sapd/libmescal.dylib`, and respawn `accountsd` + `appstored.real`.

---

## 3. Running Downloaded App Store Apps (Open-Source Pipeline Guide)

Because `ios-redfin` runs without Apple SEP/FairPlay hardware, newly downloaded App Store `.app` bundles under `/var/containers/Bundle/Application/` need two userspace steps before `SpringBoard` can launch them:

1. **Ad-hoc Mach-O / bundle re-signing:**
   - Use an open-source ad-hoc signer (such as `ldid -S` or a custom `CS_ADHOC` signer that preserves embedded entitlements and `teamOffset`).
   - **Fresh-vnode rule:** always stream-copy each Mach-O and `_CodeSignature/CodeResources` onto a temporary `.st-new` file and atomically `rename()` it into place before modifying or re-signing. Modifying an existing vnode whose `cs_blobs` is already cached in XNU triggers `cs_invalid_page` (`SIGKILL`).
2. **FairPlay-encrypted App Store binaries (`LC_ENCRYPTION_INFO_64` `cryptid=1`):**
   - For apps downloaded from your own Apple ID, upstream open-source tools on GitHub (such as `fairplay-decrypt` for offline `.sinf`/page decryption with your own external key, and `ipatool` for CLI downloads) can be paired with a root `kqueue` (`EVFILT_VNODE`) watcher on `/var/containers/Bundle/Application` (raising its jetsam limit via `memorystatus_control`) to automatically decrypt and ad-hoc re-sign freshly installed bundles on fresh vnodes.
   - Note: stock `/usr/libexec/installd` carries `__RESTRICT,__restrict` (blocking `DYLD_INSERT_LIBRARIES`), so an out-of-process `kqueue` watcher leaves stock `installd` completely untouched.

---

## 4. `fairplayd.H2` & Kernel `FairPlayIOKit` Notes

Stock `AppleMediaServices` (`AMSFairPlayGetDeviceType`) queries `com.apple.fairplayd` over Mach IPC during `AppStore.app` startup:

- **Option A (stock public kernel, no FairPlay kext loader):** Keep `com.apple.fairplayd.H2` disabled in `/System/Library/xpc/launchd.plist` (the default from `tools/sweet-root-tweaks.py`). If `com.apple.fairplayd.H2` is left enabled without a kernel `com_apple_driver_FairPlayIOKit` provider, `fairplayd.H2` exits every 10 seconds and `AMSFairPlayGetDeviceType` blocks `AppStore.app`'s `bag.xml` request indefinitely.
- **Option B (local private kernel overlay from your own iOS 16.7.16 kernelcache):** If you have a decrypted iPhone 8 (`iPhone10,1`/`10,4`) iOS 16.7.16 kernelcache locally, you can build a private `XNU_PRIVATE_OVERLAY` publishing `com_apple_driver_FairPlayIOKit` (mapping the user-supplied kext segments RX in `kernel_pmap` and exposing `FairPlayIOKitUserClient` selectors 21/22/23/26) so `fairplayd.H2` stays up from boot. Keep any Apple-derived offsets/extractors in a local private overlay outside this public repository.
