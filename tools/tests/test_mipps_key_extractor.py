#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tooling/charging/extract-mipps-keys.py using synthetic ELF64 AArch64 fixtures."""

from __future__ import annotations

import importlib.util
import struct
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tooling" / "charging" / "extract-mipps-keys.py"

spec = importlib.util.spec_from_file_location("extract_mipps_keys", SCRIPT)
assert spec and spec.loader
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)


def enc_adr(rd: int, pc: int, target: int) -> int:
    imm = target - pc
    immlo = imm & 0x3
    immhi = (imm >> 2) & 0x7FFFF
    return 0x10000000 | (immlo << 29) | (immhi << 5) | (rd & 0x1F)


def enc_movz_w(rd: int, imm16: int) -> int:
    return 0x52800000 | ((imm16 & 0xFFFF) << 5) | (rd & 0x1F)


def enc_msub_w(rd: int, rn: int, rm: int, ra: int) -> int:
    return 0x1B008000 | ((rm & 0x1F) << 16) | ((ra & 0x1F) << 10) | ((rn & 0x1F) << 5) | (rd & 0x1F)


def enc_add_lsl(rd: int, rn: int, rm: int, shift: int) -> int:
    return 0x8B000000 | ((rm & 0x1F) << 16) | ((shift & 0x3F) << 10) | ((rn & 0x1F) << 5) | (rd & 0x1F)


def build_synthetic_elf(count: int = 10) -> tuple[bytes, list[tuple[bytes, bytes]]]:
    """Create a minimal ELF64 AArch64 image containing synthetic non-secret test tables."""
    text_vma = 0x4000
    text_off = 0x1000
    data_vma = 0x10000
    data_off = 0x2000

    seed_vma = data_vma + 0x98
    key_vma = seed_vma + count * 16

    insns = [
        enc_adr(26, text_vma + 0, seed_vma),           # adr x26, seed_vma
        enc_movz_w(9, count),                          # mov w9, #count
        enc_msub_w(8, 8, 9, 0),                        # msub w8, w8, w9, w0
        enc_add_lsl(8, 26, 8, 4),                      # add x8, x26, x8, lsl #4
        enc_adr(25, text_vma + 16, key_vma),           # adr x25, key_vma
        enc_add_lsl(7, 25, 8, 5),                      # add x7, x25, x8, lsl #5
    ]
    text_bytes = struct.pack(f"<{len(insns)}I", *insns)

    data_buf = bytearray(0x400)
    pairs: list[tuple[bytes, bytes]] = []
    for i in range(count):
        seed = bytes((0xA0 + i + j) & 0xFF for j in range(16))
        key = bytes((0x30 + i * 3 + j) & 0xFF for j in range(32))
        pairs.append((seed, key))
        data_buf[0x98 + i * 16 : 0x98 + (i + 1) * 16] = seed
        data_buf[0x98 + count * 16 + i * 32 : 0x98 + count * 16 + (i + 1) * 32] = key

    shstr = b"\x00.text\x00.data\x00.shstrtab\x00"
    shstr_off = 0x2800
    shoff = 0x2900

    img = bytearray(shoff + 4 * 64)
    # ELF64 header (LE, EM_AARCH64=183)
    img[0:16] = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
    struct.pack_into("<HHIQQQIHHHHHH", img, 16, 3, 183, 1, 0, 0, shoff, 0, 64, 0, 0, 64, 4, 3)

    img[text_off : text_off + len(text_bytes)] = text_bytes
    img[data_off : data_off + len(data_buf)] = data_buf
    img[shstr_off : shstr_off + len(shstr)] = shstr

    # Section headers: 0=NULL, 1=.text, 2=.data, 3=.shstrtab
    struct.pack_into("<IIQQQQIIQQ", img, shoff + 1 * 64, 1, 1, 6, text_vma, text_off, len(text_bytes), 0, 0, 4, 0)
    struct.pack_into("<IIQQQQIIQQ", img, shoff + 2 * 64, 7, 1, 3, data_vma, data_off, len(data_buf), 0, 0, 8, 0)
    struct.pack_into("<IIQQQQIIQQ", img, shoff + 3 * 64, 13, 3, 0, 0, shstr_off, len(shstr), 0, 0, 1, 0)
    return bytes(img), pairs


class TestMippsKeyExtractor(unittest.TestCase):
    def test_extract_and_pack_roundtrip(self) -> None:
        elf, want_pairs = build_synthetic_elf(count=10)
        got_pairs = mod.extract_keys_from_elf(elf)
        self.assertEqual(got_pairs, want_pairs)
        blob = mod.pack_pmipkey1(got_pairs)
        self.assertEqual(len(blob), 16 + 10 * 48 + 32)
        self.assertEqual(mod.verify_pmipkey1(blob), 10)

        with tempfile.TemporaryDirectory() as td:
            in_elf = Path(td) / "batterysecret"
            out_bin = Path(td) / "mipps-keys.bin"
            in_elf.write_bytes(elf)
            self.assertEqual(mod.main([str(in_elf), "--out", str(out_bin)]), 0)
            self.assertEqual(out_bin.read_bytes(), blob)
            self.assertEqual(mod.main(["--verify", str(out_bin)]), 0)

    def test_rejects_corrupt_checksum_and_non_elf(self) -> None:
        with self.assertRaises(ValueError):
            mod.extract_keys_from_elf(b"not-an-elf-binary")
        elf, _ = build_synthetic_elf(count=3)
        blob = bytearray(mod.pack_pmipkey1(mod.extract_keys_from_elf(elf)))
        blob[20] ^= 0x55
        with self.assertRaises(ValueError):
            mod.verify_pmipkey1(bytes(blob))


if __name__ == "__main__":
    unittest.main()
