#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare local Touch ID & Password.appex bindfs overlay from the device's own
sealed system extension without shipping any Apple binary in the repository.

Operations:
  1. Extract the arm64e slice from /System/Library/ExtensionKit/Extensions/
     Touch ID & Password.appex/Contents/MacOS/Touch ID & Password.
  2. Append an LC_LOAD_DYLIB command for @loader_path/libPianoTouchIDSettings.dylib
     into header padding (idempotent if already present).
  3. Re-sign ad-hoc (--pagesize 4096) preserving the original entitlements
     (codesign --force replaces any prior LC_CODE_SIGNATURE).
  4. Copy Info.plist and update the non-Apple-Touch-ID representation so System
     Settings displays the native pink Touch ID icon and "Touch ID & Password"
     (localized to "触控 ID 与密码") in the sidebar.
"""
import argparse
import pathlib
import plistlib
import shutil
import struct
import subprocess
import tempfile

FAT_MAGIC = 0xCAFEBABE
FAT_CIGAM = 0xBEBAFECA
MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
CPU_SUBTYPE_ARM64E = 2

LC_SEGMENT_64 = 0x19
LC_LOAD_DYLIB = 0x0C


def extract_arm64e(data: bytes) -> bytes:
    magic = struct.unpack_from(">I", data, 0)[0]
    if magic == FAT_MAGIC:
        nfat = struct.unpack_from(">I", data, 4)[0]
        for i in range(nfat):
            cputype, cpusubtype, offset, size, _align = struct.unpack_from(">IIIII", data, 8 + i * 20)
            if cputype == CPU_TYPE_ARM64 and (cpusubtype & 0xFF) == CPU_SUBTYPE_ARM64E:
                return data[offset : offset + size]
        raise RuntimeError("arm64e slice not found in fat Mach-O")
    le_magic = struct.unpack_from("<I", data, 0)[0]
    if le_magic == MH_MAGIC_64:
        return data
    raise RuntimeError(f"unsupported Mach-O magic: 0x{magic:08x}")


def inject_load_dylib(macho: bytes, dylib_path: str) -> bytes:
    buf = bytearray(macho)
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from("<IIIIIIII", buf, 0)
    if magic != MH_MAGIC_64:
        raise RuntimeError("expected 64-bit little-endian Mach-O")

    header_size = 32
    off = header_size
    first_sect_off = len(buf)
    already_loaded = False
    cmds = []

    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        raw = bytes(buf[off : off + cmdsize])
        if cmd == LC_SEGMENT_64:
            segname = raw[8:24].split(b"\x00", 1)[0]
            nsects = struct.unpack_from("<I", raw, 64)[0]
            sect_off = 72
            for _s in range(nsects):
                s_offset = struct.unpack_from("<I", raw, sect_off + 48)[0]
                if s_offset > 0 and s_offset < first_sect_off:
                    first_sect_off = s_offset
                sect_off += 80
        elif cmd == LC_LOAD_DYLIB:
            name_off = struct.unpack_from("<I", raw, 8)[0]
            existing = raw[name_off:].split(b"\x00", 1)[0].decode("utf-8", "ignore")
            if existing == dylib_path:
                already_loaded = True
        cmds.append((cmd, cmdsize, raw))
        off += cmdsize

    if not already_loaded:
        path_bytes = dylib_path.encode("utf-8") + b"\x00"
        cmd_size = (24 + len(path_bytes) + 7) & ~7
        new_cmd = struct.pack("<IIIIII", LC_LOAD_DYLIB, cmd_size, 24, 2, 0x00010000, 0x00010000)
        new_cmd += path_bytes.ljust(cmd_size - 24, b"\x00")
        cmds.append((LC_LOAD_DYLIB, cmd_size, new_cmd))

    new_table = b"".join(raw for _, _, raw in cmds)
    if header_size + len(new_table) > first_sect_off:
        raise RuntimeError(
            f"insufficient Mach-O header padding: need {header_size + len(new_table)}, first section at {first_sect_off}"
        )

    buf[header_size : header_size + len(new_table)] = new_table
    if len(new_table) < sizeofcmds:
        buf[header_size + len(new_table) : header_size + sizeofcmds] = b"\x00" * (sizeofcmds - len(new_table))
    struct.pack_into("<II", buf, 16, len(cmds), len(new_table))
    return bytes(buf)


def patch_info_plist(src_plist: pathlib.Path, dst_plist: pathlib.Path) -> None:
    pl = plistlib.loads(src_plist.read_bytes())
    attrs = pl.get("EXAppExtensionAttributes", {}).get("SettingsExtensionAttributes", {})
    reps = attrs.get("representations", [])
    patched = False
    for rep in reps:
        if isinstance(rep, dict) and rep.get("predicate") == "device.touchID != YES":
            rep["sidebar-iconUTTypeIdentifier"] = "com.apple.Touch-ID-Settings.Sidebar-touch-id"
            rep["sidebar-name"] = "Touch ID & Password"
            rep.pop("hiddenSearchAnchors", None)
            patched = True
    if not patched:
        raise RuntimeError("expected device.touchID != YES representation not found in Info.plist")
    dst_plist.write_bytes(plistlib.dumps(pl, fmt=plistlib.FMT_XML))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--appex", default="/System/Library/ExtensionKit/Extensions/Touch ID & Password.appex")
    ap.add_argument("--dylib", required=True, help="Path to built libPianoTouchIDSettings.dylib")
    ap.add_argument("--out", required=True, help="Output Contents directory (e.g. /private/var/piano/fingerprint/touchid-settings/Contents)")
    ap.add_argument("--entitlements", help="Optional pre-extracted entitlements plist (for offline host builds)")
    ap.add_argument("--no-sign", action="store_true")
    args = ap.parse_args()

    appex = pathlib.Path(args.appex)
    src_bin = appex / "Contents/MacOS/Touch ID & Password"
    src_plist = appex / "Contents/Info.plist"
    out_contents = pathlib.Path(args.out)
    out_macos = out_contents / "MacOS"
    out_macos.mkdir(parents=True, exist_ok=True)

    thin = extract_arm64e(src_bin.read_bytes())
    patched_bin = inject_load_dylib(thin, "@loader_path/libPianoTouchIDSettings.dylib")
    dst_bin = out_macos / "Touch ID & Password"
    dst_bin.write_bytes(patched_bin)
    dst_bin.chmod(0o755)

    dst_dylib = out_macos / "libPianoTouchIDSettings.dylib"
    shutil.copy2(args.dylib, dst_dylib)
    dst_dylib.chmod(0o755)

    patch_info_plist(src_plist, out_contents / "Info.plist")
    (out_contents / "Info.plist").chmod(0o644)

    if not args.no_sign:
        with tempfile.TemporaryDirectory() as td:
            ent_file = pathlib.Path(args.entitlements) if args.entitlements else (pathlib.Path(td) / "ent.plist")
            if not args.entitlements:
                ent_xml = subprocess.check_output(
                    ["codesign", "-d", "--entitlements", ":-", str(src_bin)],
                    stderr=subprocess.DEVNULL,
                )
                ent_file.write_bytes(ent_xml)
            subprocess.run(
                ["codesign", "--force", "--sign", "-", "--pagesize", "4096",
                 "--identifier", "com.piano.touchidsettings.dylib", str(dst_dylib)],
                check=True,
            )
            subprocess.run(
                ["codesign", "--force", "--sign", "-", "--pagesize", "4096",
                 "--identifier", "com.apple.Touch-ID-Settings.extension",
                 "--entitlements", str(ent_file), str(dst_bin)],
                check=True,
            )
            subprocess.run(["codesign", "--verify", "--verbose=2", str(dst_dylib)], check=True)
            subprocess.run(["codesign", "--verify", "--verbose=2", str(dst_bin)], check=True)

    print(f"Prepared Touch ID & Password overlay in {out_contents}")


if __name__ == "__main__":
    main()
