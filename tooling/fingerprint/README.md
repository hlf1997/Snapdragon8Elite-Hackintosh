# Goodix GF3656ZS1 fingerprint support

`PianoFingerprint` controls the reset and IRQ pins and transports GFPIA
requests to QTEE. It is in the native kext list but does not start without
`piano-fingerprint=1` (or `=2` for verbose diagnostics). No boot profile,
login policy or userland staging is changed by building it.

The driver uses two 512 KiB low-address slots for command payloads. It first
tries contiguous RAM for a large TA image. Only when `PianoCdsp` is disabled
can a load temporarily use `PIANO_CDSP_FW_BASE` instead. With CDSP enabled,
allocation failure is reported rather than overwriting PAS 18 firmware.

## Build on Debian

From the repository root with `PIANO_K27_TREE` set:

```sh
bash tooling/k27/build-native-piano-fingerprint.sh
bash drivers/PianoFingerprint/tests/run-userland.sh
bash tooling/fingerprint/build.sh
```

The first command includes the driver host tests. The second runs synthetic
protocol, IPC policy and metadata tests, both normally and with ASan/UBSan.
The last uses `MACOS_SDK`, `LLVM_BIN` and `LLD_BIN` to cross-build and verify
4 KiB signatures under `out/fingerprint/`. Signing alone does not add these
programs to a device trust cache.

## Runtime boundary

The launchd templates describe a root broker (`piano-fpd`) and an optional
Aqua lock-state agent. `piano-fp-cli` supports `status`, `init`, `probe-irq`,
`enroll`, `verify`, `list`, `rename`, `delete`, `delete-all` and `cancel`.
Enrollment requires the configured console owner. The broker associates
sensor IDs with that account in `metadata.v1`; it does not store fingerprint
images there. The optional PAM module requests a fresh sensor match and
returns `PAM_IGNORE` on failure. It is not Apple Touch ID and does not
independently validate the hardware token MAC through KeyMint.

Runtime provisioning is separate. At startup `piano-fpd` verifies with `lstat`
that `/private/var/piano`, `/private/var/piano/fingerprint` (`PIANO_FP_STORAGE_BASE`),
and `/private/var/piano/fingerprint/bin` are real directories (not symlinks)
owned by root (`uid 0`) with no group/other write bits (`!(mode & 0022)`). The
storage directory needs an `owner` file (mode 0600, numeric UID and account UUID
separated by whitespace), private `qtee-storage/`, and the owner's matching TA
and initialization inputs referenced in `piano_gfpia.c`. No firmware, calibration
data, enrollment state, account identifiers or PAM installation scripts are
distributed here.
