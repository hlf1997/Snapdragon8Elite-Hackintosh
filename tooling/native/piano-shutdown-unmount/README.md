# piano-shutdown-unmount

Lightweight `launchd` helper daemon that cleanly unmounts FSKit (`lifs` FAT32/exFAT) volumes such as `/Volumes/PIANOESP`, `/Volumes/SHARED`, and `/Volumes/tmp-mount-*` on `SIGTERM`, then terminates idle `com.apple.fskit.msdos` / `com.apple.fskit.exfat` appexes once zero FSKit mounts remain.

## Why

On macOS 27.3 (`26C5035r`), `launchd` shutdown can stall on `com.apple.fskit.msdos` / `com.apple.fskit.exfat` (producing `shutdown_stall` spindumps and delaying or deadlocking `vfs_unmountall()` when FSKit mounts are still active after `fskitd` terminates).

## Install (on tablet)

```sh
install -m 0755 piano-shutdown-unmount.sh /usr/local/libexec/piano-shutdown-unmount
install -m 0644 com.piano.shutdown-unmount.plist /Library/LaunchDaemons/com.piano.shutdown-unmount.plist
launchctl bootstrap system /Library/LaunchDaemons/com.piano.shutdown-unmount.plist
```
