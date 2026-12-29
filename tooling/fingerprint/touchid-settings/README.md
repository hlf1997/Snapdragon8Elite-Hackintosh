# Native "Touch ID & Password" System Settings Integration

Opt-in `bindfs` union overlay that integrates Xiaomi Pad 8 Pro (`piano`)
fingerprint management directly into macOS System Settings' native
**Touch ID & Password** (`触控 ID 与密码`) pane without modifying the sealed
APFS system snapshot and without shipping any Apple binary in this repository.

## How it works

1. **`patch-touchid-appex.py`** runs on the macOS build host against the
   tablet's own stock `/System/Library/ExtensionKit/Extensions/Touch ID & Password.appex`:
   - Extracts the `arm64e` slice of `Touch ID & Password`.
   - Appends an `LC_LOAD_DYLIB` load command for `@loader_path/libPianoTouchIDSettings.dylib`.
   - Updates `Info.plist`'s `device.touchID != YES` representation so System
     Settings displays the native Touch ID sidebar icon and localized
     "Touch ID & Password" title (`触控 ID 与密码`).
   - Re-signs `Touch ID & Password` ad-hoc (`--pagesize 4096`) preserving its
     original entitlements.
2. **`libPianoTouchIDSettings.dylib`** (`TouchIDSettingsInit.c` +
   `TouchIDSettingsOverlay.swift` + `XiaomiFingerprint.swift`) attaches a
   unified `NSScrollView` to `_EXSceneWindow` placing Apple's native Password
   card on top (with its floating bottom `?` help button hidden and trimmed)
   and Xiaomi Fingerprint management directly below.
3. **`piano-touchid-settings-mount`** (`com.apple.private.bindfs-allow`)
   validates root-owned permissions and mounts a single read-only union
   `bindfs` overlay at
   `/System/Library/ExtensionKit/Extensions/Touch ID & Password.appex/Contents`
   at boot via `/Library/LaunchDaemons/org.unixnu.piano-touchid-settings.plist`,
   letting stock `Resources/` and `version.plist` shine through.

## Build & Install

1. Copy the stock `Touch ID & Password.appex` from the tablet to a local
   staging directory on the build host (do **not** commit it).
2. Build the full fingerprint package with the overlay prepared automatically:
   ```bash
   bash tooling/fingerprint/build.sh --touchid-appex /path/to/Touch\ ID\ \&\ Password.appex
   ```
3. Add every path listed in `out/piano-fingerprint/trustcache-executables.txt`
   (including `piano-touchid-settings-mount`, patched `Touch ID & Password`,
   `libPianoTouchIDSettings.dylib`, and `XiaomiFingerprintHUD.app`) to the
   tablet's loadable trustcache (`kernel.macho.trustcache`).
4. Run `sudo ./install-tablet.sh LOCAL_USER ASSET_DIRECTORY --enable-touchid-settings`
   on the tablet. The installer deploys `XiaomiFingerprintHUD.app` into
   `/private/var/piano/fingerprint/XiaomiFingerprintHUD.app`, installs and
   mounts the native Touch ID overlay, and removes any legacy
   `/Library/PreferencePanes/XiaomiFingerprint.prefPane`.

## Kill Switch & Debugging

- Disable the overlay at boot without uninstalling:
  ```bash
  sudo mkdir -p /private/var/db/piano-userland/touchid-settings
  sudo touch /private/var/db/piano-userland/touchid-settings/off
  ```
- Optional layout diagnostic logging (off by default): set
  `PIANO_TOUCHID_OVERLAY_DEBUG=1` in the extension environment to log to
  `/tmp/piano-touchid-overlay.log`.
