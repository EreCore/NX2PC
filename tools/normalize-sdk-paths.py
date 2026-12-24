#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Normalize build prefixes in devkitPro assertion strings before elf2nro."""
import re
import struct
import sys
from pathlib import Path

path = Path(sys.argv[1])
data = bytearray(path.read_bytes())
if data[:6] != b"\x7fELF\x02\x01":
    raise ValueError("Expected a little-endian ELF64 file")
start, = struct.unpack_from("<Q", data, 40)
stride, count, names = struct.unpack_from("<HHH", data, 58)
headers = [struct.unpack_from("<IIQQQQ", data, start + i * stride) for i in range(count)]
table = headers[names][4]
for name, kind, flags, addr, offset, length in headers:
    if data[table + name:table + name + 8] != b".rodata\0" or flags != 2:
        continue
    for hit in re.finditer(rb"/home/[^/\x00]+/projects(?=/devkitpro/pacman-packages/)", data[offset:offset+length]):
        # Preserve offsets, including references to suffixes of pooled strings.
        prefix = b"/build/sdk"
        data[offset + hit.start():offset + hit.end()] = prefix.ljust(len(hit[0]), b"/")
        print("Normalized SDK assertion path at", hex(addr + hit.start()))
path.write_bytes(data)
