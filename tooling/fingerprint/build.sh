#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Cross-build the optional C clients and broker. No runtime assets are staged.
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$src/../.." && pwd)
out=${1:-"$root/out/fingerprint"}
toolchain=${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}
sdk=${MACOS_SDK:-$toolchain/sdks/MacOSX26.1.sdk}
llvm=${LLVM_BIN:-$toolchain/llvm/bin}
lld=${LLD_BIN:-$llvm}/ld64.lld
[[ -d "$sdk" && -x "$llvm/clang" && -x "$lld" ]] || {
    echo 'Check MACOS_SDK, LLVM_BIN and LLD_BIN (clang and ld64.lld required)' >&2
    exit 1
}
mkdir -p "$out"
out=$(cd "$out" && pwd)
cd "$src"
cc=("$llvm/clang" -target arm64-apple-macos14.0 -isysroot "$sdk" -fuse-ld=lld --ld-path="$lld"
    -std=c17 -O2 -Wall -Wextra -Werror -I "$root/drivers/PianoFingerprint" piano_ipc.c piano_ipc_policy.c)
"${cc[@]}" piano_fp_cli.c -o "$out/piano-fp-cli"
"${cc[@]}" piano_fpd.c piano_fp_client.c piano_gfpia.c piano_fp_db.c \
    -framework IOKit -framework CoreFoundation -framework SystemConfiguration -o "$out/piano-fpd"
"${cc[@]}" piano_lock_agent.c -framework IOKit -framework CoreFoundation -framework CoreGraphics \
    -o "$out/piano-lock-agent"
"${cc[@]}" -bundle pam_piano_fp.c -lpam -o "$out/pam_piano_fp.so"

signer="$root/tooling/k27/sign_macho_4k.py"
for name in piano-fp-cli piano-fpd piano-lock-agent pam_piano_fp.so; do
    python3 "$signer" "$out/$name" --identifier "org.unixnu.$name"
    python3 "$signer" "$out/$name" --verify
done
