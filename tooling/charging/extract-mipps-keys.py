#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract MiPPS authentication keys from the user's own Xiaomi Android
/vendor/bin/batterysecret binary into the PMIPKEY1 format read by PianoPower
(EFI/UniXNU/firmware/PianoPower/mipps-keys.bin).

No proprietary keys, seeds, or build-specific file offsets live in this script.
Instead, it parses the ELF64 AArch64 section table and decodes the AArch64
instructions in .text that index the 16-byte seed table (add xD, xBase, xIdx,
lsl #4) and adjacent 32-byte HMAC key table in .data/.rodata, then writes a
self-checksummed PMIPKEY1 file (mode 0600) without ever printing key material.

Usage:
  # From a locally pulled /vendor/bin/batterysecret:
  python3 tooling/charging/extract-mipps-keys.py /path/to/batterysecret \\
      --out /Volumes/PIANOESP/EFI/UniXNU/firmware/PianoPower/mipps-keys.bin

  # Directly over ADB while the tablet is booted in Android:
  python3 tooling/charging/extract-mipps-keys.py --adb \\
      --out ./mipps-keys.bin

  # Verify an existing PMIPKEY1 file (integrity only, prints no key bytes):
  python3 tooling/charging/extract-mipps-keys.py --verify mipps-keys.bin
"""

from __future__ import annotations

import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

MAGIC = b"PMIPKEY1"
ENTRY_SIZE = 48  # 16-byte seed + 32-byte key
MAX_KEYS = 16


def sign_extend(val: int, bits: int) -> int:
    sign = 1 << (bits - 1)
    return (val & (sign - 1)) - (val & sign)


def parse_elf64_aarch64(data: bytes) -> Dict[str, Tuple[int, int, int]]:
    """Return {section_name: (vma, file_offset, size)} for an ELF64 LE AArch64 binary."""
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ValueError("Input is not an ELF binary")
    ei_class, ei_data = data[4], data[5]
    if ei_class != 2 or ei_data != 1:
        raise ValueError("Expected 64-bit little-endian ELF")
    e_machine = struct.unpack_from("<H", data, 18)[0]
    if e_machine != 183:  # EM_AARCH64
        raise ValueError(f"Expected AArch64 ELF (e_machine=183), got {e_machine}")
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    if not e_shoff or e_shentsize < 64 or e_shnum == 0 or e_shstrndx >= e_shnum:
        raise ValueError("ELF has no valid section header table")

    str_sh = e_shoff + e_shstrndx * e_shentsize
    if str_sh + 64 > len(data):
        raise ValueError("Truncated section header string table")
    str_off, str_sz = struct.unpack_from("<QQ", data, str_sh + 24)
    shstr = data[str_off : str_off + str_sz]

    sections: Dict[str, Tuple[int, int, int]] = {}
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        if off + 64 > len(data):
            break
        sh_name, _sh_type, _sh_flags, sh_addr, sh_offset, sh_size = struct.unpack_from("<IIQQQQ", data, off)
        end = shstr.find(b"\x00", sh_name)
        name = shstr[sh_name:end].decode("ascii", errors="ignore") if end != -1 else ""
        if name:
            sections[name] = (sh_addr, sh_offset, sh_size)
    return sections


def vma_to_file_offset(sections: Dict[str, Tuple[int, int, int]], vma: int, size: int) -> Optional[int]:
    for name in (".data", ".rodata", ".data.rel.ro"):
        if name not in sections:
            continue
        svma, soff, ssz = sections[name]
        if svma <= vma and (vma - svma) + size <= ssz:
            return soff + (vma - svma)
    return None


def decode_adr_or_adrp_add(insns: List[int], text_vma: int, idx: int, reg: int, lookback: int = 32) -> Optional[int]:
    """Walk backwards from insns[idx] to resolve an ADR or ADRP+ADD setting register `reg`."""
    add_imm: Optional[int] = None
    start = max(0, idx - lookback)
    for j in range(idx - 1, start - 1, -1):
        w = insns[j]
        pc = text_vma + j * 4
        rd = w & 0x1F
        if rd != reg:
            continue
        # ADR Xd, label: op=0, bits[28:24]=10000 -> (w & 0x9F000000) == 0x10000000
        if (w & 0x9F000000) == 0x10000000:
            immlo = (w >> 29) & 0x3
            immhi = (w >> 5) & 0x7FFFF
            imm = sign_extend((immhi << 2) | immlo, 21)
            return pc + imm
        # ADD Xd, Xn, #imm12 (sh=0 or 1): (w & 0xFF800000) == 0x91000000
        if (w & 0xFF800000) == 0x91000000 and add_imm is None:
            rn = (w >> 5) & 0x1F
            if rn == reg:
                imm12 = (w >> 10) & 0xFFF
                sh = (w >> 22) & 1
                add_imm = imm12 << (12 if sh else 0)
                continue
        # ADRP Xd, label: op=1, bits[28:24]=10000 -> (w & 0x9F000000) == 0x90000000
        if (w & 0x9F000000) == 0x90000000:
            immlo = (w >> 29) & 0x3
            immhi = (w >> 5) & 0x7FFFF
            imm = sign_extend((immhi << 2) | immlo, 21) << 12
            base = (pc & ~0xFFF) + imm
            return base + (add_imm or 0)
        # Register overwritten by another instruction
        break
    return None


def find_nearby_mod_count(insns: List[int], idx: int, window: int = 24) -> Optional[int]:
    """Locate `mov w?, #count` followed by `msub` (used for `rand() % count`) near idx."""
    start = max(0, idx - window)
    for j in range(start, idx):
        w = insns[j]
        # MSUB Wd, Wn, Wm, Wa: (w & 0xFFE08000) == 0x1B008000
        if (w & 0xFFE08000) == 0x1B008000:
            rm = (w >> 16) & 0x1F
            rn = (w >> 5) & 0x1F
            for k in range(j - 1, max(0, j - 10) - 1, -1):
                kw = insns[k]
                # MOVZ Wd, #imm16 (hw=0): (kw & 0xFFE00000) == 0x52800000
                if (kw & 0xFFE00000) == 0x52800000:
                    krd = kw & 0x1F
                    imm16 = (kw >> 5) & 0xFFFF
                    if krd in (rm, rn) and 1 <= imm16 <= MAX_KEYS:
                        return imm16
    return None


def find_stride_table_candidates(insns: List[int], text_vma: int, sections: Dict[str, Tuple[int, int, int]],
                                 shift: int, min_bytes: int) -> List[Tuple[int, int, Optional[int]]]:
    """Find (insn_idx, target_vma, nearby_count) for `add xD, xBase, xIdx, lsl #shift`."""
    out: List[Tuple[int, int, Optional[int]]] = []
    for i, w in enumerate(insns):
        # ADD (shifted register, 64-bit, LSL): sf=1 op=0 S=0 01011 shift=00 0 Rm imm6 Rn Rd
        if (w & 0xFFE0FC00) == (0x8B000000 | (shift << 10)):
            rn = (w >> 5) & 0x1F
            target = decode_adr_or_adrp_add(insns, text_vma, i, rn)
            if target is not None and vma_to_file_offset(sections, target, min_bytes) is not None:
                out.append((i, target, find_nearby_mod_count(insns, i)))
    return out


def entries_look_populated(data: bytes, seed_off: int, key_off: int, count: int) -> bool:
    for i in range(count):
        seed = data[seed_off + i * 16 : seed_off + (i + 1) * 16]
        key = data[key_off + i * 32 : key_off + (i + 1) * 32]
        if len(seed) != 16 or len(key) != 32:
            return False
        if not any(seed) or not any(key):
            return False
    return True


def extract_keys_from_elf(data: bytes) -> List[Tuple[bytes, bytes]]:
    sections = parse_elf64_aarch64(data)
    if ".text" not in sections:
        raise ValueError("ELF has no .text section")
    text_vma, text_off, text_sz = sections[".text"]
    if text_off + text_sz > len(data) or text_sz < 16:
        raise ValueError("Invalid .text section bounds")
    n_insns = text_sz // 4
    insns = list(struct.unpack_from(f"<{n_insns}I", data, text_off))

    seed_cands = find_stride_table_candidates(insns, text_vma, sections, shift=4, min_bytes=16)
    key_cands = find_stride_table_candidates(insns, text_vma, sections, shift=5, min_bytes=32)

    # Prefer seed candidates accompanied by an explicit `rand() % count` divisor.
    seed_cands.sort(key=lambda c: (c[2] is None, c[0]))

    for _sidx, seed_vma, mod_count in seed_cands:
        count = mod_count or 10
        if not (1 <= count <= MAX_KEYS):
            continue
        seed_off = vma_to_file_offset(sections, seed_vma, count * 16)
        if seed_off is None:
            continue

        # 1) Check explicit lsl #5 key table references matching adjacent layout first.
        key_vma_choices: List[int] = []
        adjacent_vma = seed_vma + count * 16
        for _kidx, kvma, _kmod in key_cands:
            if kvma == adjacent_vma and kvma not in key_vma_choices:
                key_vma_choices.append(kvma)
        for _kidx, kvma, _kmod in key_cands:
            if kvma != seed_vma and kvma not in key_vma_choices:
                key_vma_choices.append(kvma)
        if adjacent_vma not in key_vma_choices:
            key_vma_choices.append(adjacent_vma)

        for key_vma in key_vma_choices:
            key_off = vma_to_file_offset(sections, key_vma, count * 32)
            if key_off is None:
                continue
            if entries_look_populated(data, seed_off, key_off, count):
                pairs: List[Tuple[bytes, bytes]] = []
                for i in range(count):
                    seed = data[seed_off + i * 16 : seed_off + (i + 1) * 16]
                    key = data[key_off + i * 32 : key_off + (i + 1) * 32]
                    pairs.append((seed, key))
                return pairs

    raise ValueError("Could not locate MiPPS seed/key tables in the supplied batterysecret ELF")


def pack_pmipkey1(pairs: List[Tuple[bytes, bytes]]) -> bytes:
    if not (1 <= len(pairs) <= MAX_KEYS):
        raise ValueError(f"Invalid key count {len(pairs)} (expected 1..{MAX_KEYS})")
    payload = bytearray()
    payload += MAGIC
    payload += struct.pack("<II", len(pairs), ENTRY_SIZE)
    for seed, key in pairs:
        if len(seed) != 16 or len(key) != 32:
            raise ValueError("Each entry must be 16-byte seed + 32-byte key")
        payload += seed + key
    digest = hashlib.sha256(payload).digest()
    return bytes(payload) + digest


def verify_pmipkey1(blob: bytes) -> int:
    if len(blob) < 16 + ENTRY_SIZE + 32 or blob[:8] != MAGIC:
        raise ValueError("Bad PMIPKEY1 header or length")
    count, entry = struct.unpack_from("<II", blob, 8)
    if not (1 <= count <= MAX_KEYS) or entry != ENTRY_SIZE:
        raise ValueError(f"Unsupported PMIPKEY1 header count={count} entry={entry}")
    expected_len = 16 + ENTRY_SIZE * count + 32
    if len(blob) != expected_len:
        raise ValueError(f"Unexpected length {len(blob)} (expected {expected_len})")
    want = blob[-32:]
    got = hashlib.sha256(blob[:-32]).digest()
    if got != want:
        raise ValueError("PMIPKEY1 SHA-256 checksum mismatch")
    return count


def pull_batterysecret_adb(dest: Path) -> None:
    res = subprocess.run(["adb", "pull", "/vendor/bin/batterysecret", str(dest)], capture_output=True, text=True)
    if res.returncode == 0 and dest.is_file() and dest.stat().st_size > 64:
        return
    # On rooted HyperOS builds where SELinux denies direct adb pull of /vendor/bin/batterysecret,
    # fall back to streaming via `adb exec-out su -c 'cat /vendor/bin/batterysecret'`.
    su_res = subprocess.run(
        ["adb", "exec-out", "su", "-c", "cat /vendor/bin/batterysecret"],
        capture_output=True,
    )
    if su_res.returncode == 0 and su_res.stdout[:4] == b"\x7fELF":
        fd = os.open(dest, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        try:
            os.write(fd, su_res.stdout)
        finally:
            os.close(fd)
        return
    raise RuntimeError(
        "Could not pull /vendor/bin/batterysecret via adb (ensure the device is booted in Android "
        "with USB debugging enabled, or unpack /vendor/bin/batterysecret from your own HyperOS ROM "
        f"vendor.img and pass it as a local path): {res.stderr.strip()}"
    )


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Locally extract PMIPKEY1 mipps-keys.bin from the user's own /vendor/bin/batterysecret"
    )
    ap.add_argument("input", nargs="?", help="Path to local /vendor/bin/batterysecret ELF binary")
    ap.add_argument("--adb", action="store_true", help="Pull /vendor/bin/batterysecret from an Android device over adb")
    ap.add_argument("--verify", metavar="FILE", help="Verify an existing mipps-keys.bin without printing any keys")
    ap.add_argument("--out", "-o", help="Output path (e.g. /Volumes/PIANOESP/EFI/UniXNU/firmware/PianoPower/mipps-keys.bin)")
    args = ap.parse_args(argv)

    if args.verify:
        blob = Path(args.verify).read_bytes()
        count = verify_pmipkey1(blob)
        print(f"OK: valid PMIPKEY1 file ({len(blob)} bytes, {count} key pairs, SHA-256 verified)")
        return 0

    if not args.out:
        ap.error("--out is required unless --verify is used")
    if bool(args.input) == bool(args.adb):
        ap.error("Specify either an input batterysecret path or --adb")

    if args.adb:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td) / "batterysecret"
            pull_batterysecret_adb(tmp)
            elf_bytes = tmp.read_bytes()
    else:
        elf_bytes = Path(args.input).read_bytes()

    pairs = extract_keys_from_elf(elf_bytes)
    blob = pack_pmipkey1(pairs)
    count = verify_pmipkey1(blob)

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = out_path.with_suffix(out_path.suffix + ".tmp")
    fd = os.open(tmp_out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        os.write(fd, blob)
    finally:
        os.close(fd)
    os.replace(tmp_out, out_path)
    try:
        os.chmod(out_path, 0o600)
    except OSError:
        pass
    print(f"Wrote {out_path} ({len(blob)} bytes, {count} key pairs, SHA-256 verified)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
