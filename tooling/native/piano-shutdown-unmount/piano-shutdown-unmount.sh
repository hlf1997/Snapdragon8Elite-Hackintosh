#!/bin/sh
# Unmount FSKit (lifs) and stray tmp-mount volumes on SIGTERM before launchd kills
# fskitd/com.apple.fskit.*, and terminate stubborn fskit appexes after unmount so
# neither launchd spindump nor kernel vfs_unmountall() stalls on reboot.
set -u
export PATH="/sbin:/usr/sbin:/bin:/usr/bin"
LOG="/private/var/log/piano-shutdown-unmount.log"

ts() { /bin/date "+%Y-%m-%d %H:%M:%S"; }
log() { echo "$(ts) $*" >> "$LOG" 2>/dev/null || true; }

do_unmount() {
  log "=== SIGTERM received ==="
  /usr/bin/pkill -TERM -f "MobileSoftwareUpdate.CleanupPreparePathService" >/dev/null 2>&1 || true

  for pass in 1 2; do
    for mp in /Volumes/PIANOESP /Volumes/SHARED /Volumes/tmp-mount-*; do
      if [ -d "$mp" ] && /sbin/mount | /usr/bin/grep -Fq " on $mp "; then
        out=$(/sbin/umount -f "$mp" 2>&1)
        rc=$?
        log "pass=$pass umount -f $mp rc=$rc ${out:+msg=$out}"
      fi
    done
    for mp in $(/sbin/mount | /usr/bin/awk "/fskit/{print \$3}"); do
      case "$mp" in
        /Volumes/*)
          out=$(/sbin/umount -f "$mp" 2>&1)
          rc=$?
          log "pass=$pass umount-fskit $mp rc=$rc ${out:+msg=$out}"
          ;;
      esac
    done
    rem=$(/sbin/mount | /usr/bin/grep -c "fskit" || true)
    [ "$rem" = "0" ] && break
    /bin/sleep 0.2
  done

  rem=$(/sbin/mount | /usr/bin/grep -c "fskit" || true)
  log "fskit mounts remaining=$rem"
  if [ "$rem" = "0" ]; then
    /usr/bin/killall -9 com.apple.fskit.msdos com.apple.fskit.exfat >/dev/null 2>&1 || true
    log "killed idle fskit appexes"
  fi
  /bin/sync >/dev/null 2>&1 || true
  log "=== done ==="
  exit 0
}

trap do_unmount TERM INT HUP

while :; do
  /bin/sleep 3600 &
  wait $! || true
done
