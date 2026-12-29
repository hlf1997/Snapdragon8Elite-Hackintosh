# Xiaomi Fingerprint for piano

The root broker is the sole normal owner of `PianoFingerprintUserClient`.
`piano-fp-cli` and Xiaomi Fingerprint.app use its launchd Unix socket. The
broker checks peer credentials and binds the configured local UID to its
Directory Services UUID. Enrollment requires that account at the console.

The GFPIA engine uses the Phase 2A ABI directly. A reset invalidates the kext's
controller reference, so the engine looks it up again before replaying the
ten captured payloads. Generation changes invalidate in-flight capture.
Sleep cancels the capture and sends screen-off when the broker can acquire
the sensor. Wake replays initialization when a session was open. An idle
session releases the kernel connection after 60 seconds.

The TA manages the encrypted biometric templates in `qtee-storage`.
`metadata.v1` is a root-only, versioned structured file with owner UID,
Goodix IDs, friendly names, and feature preferences. It contains no templates
or hardware authentication tokens. A sensor template absent from that file
has no account association and cannot pass broker authentication.
`delete-all` deletes only the configured account's templates.

## Build and install

From the macOS build host, run these commands.

```sh
bash drivers/PianoFingerprint/tests/run-userland.sh
bash tooling/fingerprint/build.sh
# Optional: also prepare the native System Settings "Touch ID & Password" overlay
# using the tablet's own stock Touch ID & Password.appex (never committed to git):
bash tooling/fingerprint/build.sh --touchid-appex /path/to/Touch\ ID\ \&\ Password.appex
```

The build uses an arm64/arm64e macOS SDK and emits 4 KiB ad-hoc CodeDirectories
(including standalone `XiaomiFingerprintHUD.app`, `piano-touchid-settings-mount`,
`libPianoTouchIDSettings.dylib`, and nested inner-first signing inside
`XiaomiFingerprint.prefPane`). Add all paths in
`out/piano-fingerprint/trustcache-executables.txt` to the tablet's matching
trust cache before staging the output directory. The list contains the app
bundle, standalone lock-screen HUD, native Touch ID Settings mount/overlay
binaries, and fallback preference pane Mach-O paths.

On the tablet, supply a separate directory with these inputs from the same unit.

```text
firmware/gfpia.mdt
init/payload-{1000,1001,1005,1014,1113-asp-{0,1,2},1113-palm-{0,1,2}}.bin
data/vendor_de/0/fpdata/{gf_calibration.so,gf_fdt_base.so,gf_module_info_0.so,gf_otp_info.so}
persist/data/fingerprint_version
```

Run `sudo ./install-tablet.sh LOCAL_USER ASSET_DIRECTORY` from the staged build
output. It provisions the runtime tree, app, standalone `XiaomiFingerprintHUD.app`
at `/private/var/piano/fingerprint/XiaomiFingerprintHUD.app`, LaunchDaemon, and
Aqua LaunchAgent. When `touchid-settings/Contents` was prepared via
`build.sh --touchid-appex ...` (or `--enable-touchid-settings` is passed), it
also installs and mounts the native System Settings "Touch ID & Password"
(`触控 ID 与密码`) overlay via `org.unixnu.piano-touchid-settings` and removes
any legacy `/Library/PreferencePanes/XiaomiFingerprint.prefPane` (see
`touchid-settings/README.md` for details and the kill switch). Otherwise, it
installs `/Library/PreferencePanes/XiaomiFingerprint.prefPane` as a fallback.
Existing QTEE seed files are retained. Pass `--enable-sudo-pam` to append the
optional `sudo_local` entry and/or `--enable-lock-pam` to add `pam_piano_fp.so`
to `/etc/pam.d/screensaver` and `/etc/pam.d/screensaver_new`. Enable the
corresponding toggles in the app or System Settings pane after enrolling. Run
`sudo ./uninstall-tablet.sh` to remove the PAM entries, Touch ID Settings mount,
and runtime executables while retaining enrollment metadata and the QTEE store.

Use the CLI from the enrolled owner's account for `enroll`, `verify`, `list`,
`rename`, `delete`, `delete-all`, and `cancel`. Both the owner and root can run
`daemon-ping`, `status`, `init`, and `probe-irq`. With the daemon running, use
`probe-irq` while touching the sensor to check GPIO 85.

## Authentication scope

The sudo adapter requires a fresh match for the owner and a matching random
operation challenge in the HAT returned directly by the trusted GFPIA TA.
Phase 2A exposes GFPIA only, so this flow does not independently validate the
HAT MAC through KeyMint. The adapter returns `PAM_IGNORE` for busy, slow,
missing, disabled, or failed fingerprint authentication so the existing
password module can run. Sudo end-to-end behavior and HAT interoperability
require qualification on the tablet.

The Aqua agent (`piano-lock-agent`) enforces screen lock across sleep/wake,
supervises `XiaomiFingerprintHUD.app` (`--lock-hud`), and reports console lock
state changes to `piano-fpd` over an authenticated local GUI session. When
`--enable-lock-pam` is installed and the lock-screen toggle is enabled in the
app/PreferencePane, `piano-fpd` continuously watches the sensor while the
console is locked, publishes HUD phases to `/var/run/piano-fp-lock.json`, issues
a short-lived hardware-verified lock receipt upon a valid GFPIA match, and
triggers `pam_piano_fp.so` (`screensaver` / `screensaver_new`) to complete
native lock-screen unlock without storing the account password. Management
actions (`enroll`, `delete`, `delete-all`, `rename`, policy toggles) require an
unlocked local graphical session belonging to the configured owner.
