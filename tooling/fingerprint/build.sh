#!/bin/bash
set -euo pipefail
src="$(cd -- "$(dirname -- "$0")" && pwd)"
root="$(cd -- "$src/../.." && pwd)"
out="$root/out/piano-fingerprint"
app="Xiaomi Fingerprint.app"
prefpane="XiaomiFingerprint.prefPane"
standalone_hud="XiaomiFingerprintHUD.app"
hudapp="$prefpane/Contents/Helpers/XiaomiFingerprintHUD.app"
touchid_src="$src/touchid-settings"
touchid_appex="${TOUCHID_APPEX_SRC:-}"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --touchid-appex)
      [[ $# -ge 2 ]] || { echo "Missing argument for --touchid-appex" >&2; exit 1; }
      touchid_appex="$2"
      shift 2
      ;;
    *)
      echo "Usage: $0 [--touchid-appex /path/to/Touch\\ ID\\ \\&\\ Password.appex]" >&2
      exit 1
      ;;
  esac
done
stage="$(mktemp -d "${TMPDIR:-/tmp}/piano-fingerprint-build.XXXXXX")"
trap 'rm -rf -- "$stage"' EXIT
export CLANG_MODULE_CACHE_PATH="$stage/clang-cache"

# --sdk avoids the machine's default Command Line Tools SDK selection.
sdk="$(xcrun --sdk macosx --show-sdk-path)"
cc="$(xcrun --sdk macosx --find clang)"
swift="$(xcrun --sdk macosx --find swiftc)"
common=(-target arm64-apple-macos27.0 -isysroot "$sdk" -std=c17 -O2 -Wall -Wextra -Werror
        -I "$root/drivers/PianoFingerprint")
common_arm64e=(-target arm64e-apple-macos27.0 -isysroot "$sdk" -std=c17 -O2 -Wall -Wextra -Werror
        -I "$root/drivers/PianoFingerprint")
mkdir -p "$stage/$app/Contents/MacOS" "$stage/$app/Contents/Resources" \
         "$stage/$standalone_hud/Contents/MacOS" "$stage/$standalone_hud/Contents/Resources" \
         "$stage/$prefpane/Contents/MacOS" "$stage/$prefpane/Contents/Resources" \
         "$stage/$hudapp/Contents/MacOS" "$stage/$hudapp/Contents/Resources"
"$cc" "${common[@]}" -c "$src/piano_ipc.c" -o "$stage/ipc.o"
"$cc" "${common[@]}" -c "$src/piano_ipc_policy.c" -o "$stage/policy.o"
ipc=("$stage/ipc.o" "$stage/policy.o")
"$cc" "${common_arm64e[@]}" -c "$src/piano_ipc.c" -o "$stage/ipc_e.o"
"$cc" "${common_arm64e[@]}" -c "$src/piano_ipc_policy.c" -o "$stage/policy_e.o"
"$cc" "${common_arm64e[@]}" -c "$touchid_src/TouchIDSettingsInit.c" -o "$stage/touchid_init_e.o"
ipc_e=("$stage/ipc_e.o" "$stage/policy_e.o" "$stage/touchid_init_e.o")
"$cc" "${common[@]}" "$src/piano_fp_cli.c" "${ipc[@]}" -o "$stage/piano-fp-cli"
"$cc" "${common[@]}" "$src/piano_fpd.c" "$src/piano_fp_client.c" "$src/piano_gfpia.c" "$src/piano_fp_db.c" "${ipc[@]}" \
  -lbsm -framework IOKit -framework CoreFoundation -framework SystemConfiguration -o "$stage/piano-fpd"
"$cc" "${common[@]}" "$src/piano_lock_agent.c" "${ipc[@]}" -framework IOKit -framework CoreFoundation -framework CoreGraphics -o "$stage/piano-lock-agent"
"$cc" "${common[@]}" -bundle "$src/pam_piano_fp.c" "${ipc[@]}" -lpam -o "$stage/pam_piano_fp.so"
"$cc" "${common_arm64e[@]}" "$touchid_src/piano-touchid-settings-mount.c" -o "$stage/piano-touchid-settings-mount"
"$swift" -target arm64-apple-macos27.0 -sdk "$sdk" -swift-version 5 -module-cache-path "$stage/swift-cache" \
  -parse-as-library -O -import-objc-header "$src/piano_ipc.h" "$src/XiaomiFingerprint.swift" "${ipc[@]}" \
  -framework SwiftUI -framework AppKit -framework CoreGraphics -framework IOKit \
  -o "$stage/$app/Contents/MacOS/Xiaomi Fingerprint"
"$swift" -target arm64-apple-macos27.0 -sdk "$sdk" -swift-version 5 -module-cache-path "$stage/swift-cache" \
  -parse-as-library -O -DPREFPANE -emit-library -Xlinker -bundle \
  -import-objc-header "$src/piano_ipc.h" "$src/XiaomiFingerprint.swift" "$src/XiaomiFingerprintPrefPane.swift" "${ipc[@]}" \
  -framework SwiftUI -framework AppKit -framework CoreGraphics -framework IOKit -framework PreferencePanes \
  -o "$stage/$prefpane/Contents/MacOS/XiaomiFingerprint"
"$swift" -target arm64e-apple-macos27.0 -sdk "$sdk" -swift-version 5 -module-cache-path "$stage/swift-cache" \
  -parse-as-library -O -DPREFPANE -emit-library \
  -import-objc-header "$src/piano_ipc.h" "$src/XiaomiFingerprint.swift" "$touchid_src/TouchIDSettingsOverlay.swift" "${ipc_e[@]}" \
  -framework SwiftUI -framework AppKit -framework CoreGraphics -framework IOKit \
  -Xlinker -install_name -Xlinker @loader_path/libPianoTouchIDSettings.dylib \
  -o "$stage/libPianoTouchIDSettings.dylib"
xcrun swift "$src/make_icon.swift" "$stage/$app/Contents/Resources/AppIcon.icns"
cp "$stage/$app/Contents/Resources/AppIcon.icns" "$stage/$prefpane/Contents/Resources/AppIcon.icns"
cp "$stage/$app/Contents/MacOS/Xiaomi Fingerprint" "$stage/$standalone_hud/Contents/MacOS/Xiaomi Fingerprint"
cp "$stage/$app/Contents/Resources/AppIcon.icns" "$stage/$standalone_hud/Contents/Resources/AppIcon.icns"
cp "$stage/$app/Contents/MacOS/Xiaomi Fingerprint" "$stage/$hudapp/Contents/MacOS/Xiaomi Fingerprint"
cp "$stage/$app/Contents/Resources/AppIcon.icns" "$stage/$hudapp/Contents/Resources/AppIcon.icns"
cp "$src/Info.plist" "$stage/$app/Contents/Info.plist"
cp "$src/PrefPane-Info.plist" "$stage/$prefpane/Contents/Info.plist"
cp "$src/HUD-Info.plist" "$stage/$standalone_hud/Contents/Info.plist"
cp "$src/HUD-Info.plist" "$stage/$hudapp/Contents/Info.plist"
plutil -lint "$src/Info.plist" "$src/PrefPane-Info.plist" "$src/HUD-Info.plist" "$src/piano-fpd.entitlements" \
  "$src/org.unixnu.piano-fingerprint.plist" "$src/org.unixnu.piano-fingerprint.lock-agent.plist" \
  "$touchid_src/mount-entitlements.plist" "$touchid_src/org.unixnu.piano-touchid-settings.plist"

binaries=(piano-fp-cli piano-fpd piano-lock-agent pam_piano_fp.so piano-touchid-settings-mount libPianoTouchIDSettings.dylib)
# Sign nested helper bundle inner-first before signing the enclosing prefPane.
for binary in "${binaries[@]}" "$app" "$standalone_hud" "$hudapp" "$prefpane"; do
  if [[ "$binary" == "piano-fpd" ]]; then
    codesign --force --sign - --pagesize 4096 --entitlements "$src/piano-fpd.entitlements" "$stage/$binary"
  elif [[ "$binary" == "piano-touchid-settings-mount" ]]; then
    codesign --force --sign - --pagesize 4096 --entitlements "$touchid_src/mount-entitlements.plist" "$stage/$binary"
  elif [[ "$binary" == "libPianoTouchIDSettings.dylib" ]]; then
    codesign --force --sign - --pagesize 4096 --identifier "com.piano.touchidsettings.dylib" "$stage/$binary"
  else
    codesign --force --sign - --pagesize 4096 "$stage/$binary"
  fi
  codesign --verify --strict --verbose=2 "$stage/$binary"
done
codesign --verify --strict --verbose=2 "$stage/$app/Contents/MacOS/Xiaomi Fingerprint"
codesign --verify --strict --verbose=2 "$stage/$standalone_hud/Contents/MacOS/Xiaomi Fingerprint"
codesign --verify --strict --verbose=2 "$stage/$hudapp/Contents/MacOS/Xiaomi Fingerprint"
codesign --verify --strict --verbose=2 "$stage/$prefpane/Contents/MacOS/XiaomiFingerprint"
mkdir -p "$out"
for binary in "${binaries[@]}"; do
  install -m 0755 "$stage/$binary" "$out/$binary"
done
rm -rf "$out/$app" "$out/$standalone_hud" "$out/$prefpane"
ditto "$stage/$app" "$out/$app"
ditto "$stage/$standalone_hud" "$out/$standalone_hud"
ditto "$stage/$prefpane" "$out/$prefpane"
for plist in "$src"/org.unixnu.piano-fingerprint*.plist "$touchid_src"/org.unixnu.piano-touchid-settings.plist; do
  install -m 0644 "$plist" "$out/${plist##*/}"
done
for script in install-tablet.sh uninstall-tablet.sh; do
  install -m 0755 "$src/$script" "$out/$script"
done
install -m 0755 "$touchid_src/patch-touchid-appex.py" "$out/patch-touchid-appex.py"

if [[ -n "$touchid_appex" ]]; then
  rm -rf "$out/touchid-settings"
  python3 "$touchid_src/patch-touchid-appex.py" \
    --appex "$touchid_appex" \
    --dylib "$out/libPianoTouchIDSettings.dylib" \
    --out "$out/touchid-settings/Contents"
fi

{
  for binary in "${binaries[@]}" \
                "$app/Contents/MacOS/Xiaomi Fingerprint" \
                "$standalone_hud/Contents/MacOS/Xiaomi Fingerprint" \
                "$hudapp/Contents/MacOS/Xiaomi Fingerprint" \
                "$prefpane/Contents/MacOS/XiaomiFingerprint"; do
    printf '%s\n' "$out/$binary"
  done
  if [[ -f "$out/touchid-settings/Contents/MacOS/Touch ID & Password" ]]; then
    printf '%s\n' "$out/touchid-settings/Contents/MacOS/Touch ID & Password"
    printf '%s\n' "$out/touchid-settings/Contents/MacOS/libPianoTouchIDSettings.dylib"
  fi
} > "$out/trustcache-executables.txt"
cat "$out/trustcache-executables.txt"
