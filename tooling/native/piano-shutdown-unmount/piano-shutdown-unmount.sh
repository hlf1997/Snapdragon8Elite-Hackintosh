#!/bin/sh
# Best-effort early unmount of FSKit/lifs and stray tmp-mount volumes on SIGTERM.
# Note: launchd signals daemons and fskitd in parallel on shutdown, so this helper
# syncs and unmounts immediately (graceful umount on pass 1, forced umount -f on
# pass 2) while kernel patch 0033 (MNTK_SYSTEM on Data + 60 s watchdog) remains
# the authoritative safety net.
set -u
export PATH="/sbin:/usr/sbin:/bin:/usr/bin"
LOG="/private/var/log/piano-shutdown-unmount.log"
SLEEP_PID=""

ts() { /bin/date "+%Y-%m-%d %H:%M:%S"; }
log() { echo "$(ts) $*" >> "$LOG" 2>/dev/null || true; }

cleanup_sleep() {
  if [ -n "$SLEEP_PID" ]; then
    /bin/kill "$SLEEP_PID" >/dev/null 2>&1 || true
    SLEEP_PID=""
  fi
}

# Print mount points under /Volumes/ whose mount options mention fskit or lifs,
# one path per line without word-splitting (preserves spaces such as "NO NAME").
list_fskit_mounts() {
  /sbin/mount | /usr/bin/awk '
    /\([^()]*(fskit|lifs)[^()]*\)$/ {
      i = index($0, " on /Volumes/");
      if (i > 0) {
        s = substr($0, i + 4);
        sub(/ \([^()]*\)$/, "", s);
        print s;
      }
    }'
}

# Count all active fskit/lifs mounts across every mountpoint (including outside /Volumes/)
# so we never SIGKILL fskit appexes while any fskit/lifs volume is still mounted.
count_all_fskit_mounts() {
  /sbin/mount | /usr/bin/awk '
    BEGIN { n = 0 }
    /\([^()]*(fskit|lifs)[^()]*\)$/ { n++ }
    END { print n }'
}

is_mounted() {
  /sbin/mount | TARGET="$1" /usr/bin/awk '
    BEGIN { target = ENVIRON["TARGET"]; found = 0 }
    {
      i = index($0, " on /");
      if (i > 0) {
        s = substr($0, i + 4);
        sub(/ \([^()]*\)$/, "", s);
        if (s == target) { found = 1; exit 0; }
      }
    }
    END { exit (found ? 0 : 1) }'
}

targets_remaining() {
  for mp in /Volumes/PIANOESP /Volumes/SHARED /Volumes/tmp-mount-*; do
    if [ -d "$mp" ] && is_mounted "$mp"; then
      return 0
    fi
  done
  rem=$(list_fskit_mounts | /usr/bin/wc -l | /usr/bin/tr -d ' ')
  [ "$rem" != "0" ]
}

do_unmount() {
  cleanup_sleep
  log "=== SIGTERM received ==="
  /bin/sync >/dev/null 2>&1 || true
  /usr/bin/pkill -TERM -f "MobileSoftwareUpdate.CleanupPreparePathService" >/dev/null 2>&1 || true

  for pass in 1 2; do
    for mp in /Volumes/PIANOESP /Volumes/SHARED /Volumes/tmp-mount-*; do
      if [ -d "$mp" ] && is_mounted "$mp"; then
        if [ "$pass" = "1" ]; then
          out=$(/sbin/umount "$mp" 2>&1)
          rc=$?
          log "pass=$pass umount $mp rc=$rc ${out:+msg=$out}"
        else
          out=$(/sbin/umount -f "$mp" 2>&1)
          rc=$?
          log "pass=$pass umount -f $mp rc=$rc ${out:+msg=$out}"
        fi
      fi
    done

    list_fskit_mounts | while IFS= read -r mp; do
      [ -n "$mp" ] || continue
      if [ "$pass" = "1" ]; then
        out=$(/sbin/umount "$mp" 2>&1)
        rc=$?
        log "pass=$pass umount-fskit $mp rc=$rc ${out:+msg=$out}"
      else
        out=$(/sbin/umount -f "$mp" 2>&1)
        rc=$?
        log "pass=$pass umount-fskit -f $mp rc=$rc ${out:+msg=$out}"
      fi
    done

    if ! targets_remaining; then
      break
    fi
    if [ "$pass" = "1" ]; then
      /bin/sleep 0.2
    fi
  done

  rem=$(count_all_fskit_mounts)
  log "fskit/lifs mounts remaining(all)=$rem"
  if [ "$rem" = "0" ]; then
    /usr/bin/killall -9 com.apple.fskit.msdos com.apple.fskit.exfat >/dev/null 2>&1 || true
    log "killed idle fskit appexes"
  fi
  /bin/sync >/dev/null 2>&1 || true
  log "=== done ==="
  exit 0
}

trap cleanup_sleep EXIT
trap do_unmount TERM INT HUP

while :; do
  /bin/sleep 3600 &
  SLEEP_PID=$!
  wait "$SLEEP_PID" || true
  SLEEP_PID=""
done
