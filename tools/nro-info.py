#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Prints what an NRO carries: NACP title, author, version, icon size, SHA-256.
import hashlib, struct, sys
p = sys.argv[1]
d = open(p, "rb").read()
assert d[0x10:0x14] == b"NRO0", "invalid NRO"
size = struct.unpack_from("<I", d, 0x18)[0]
aset = d[size:]
assert aset[:4] == b"ASET", "missing assets"
icon_off, icon_sz, nacp_off, nacp_sz = struct.unpack_from("<QQQQ", aset, 8)
nacp = aset[nacp_off:nacp_off + nacp_sz]
name = nacp[0:0x200].split(b"\0")[0].decode()
author = nacp[0x200:0x300].split(b"\0")[0].decode()
version = nacp[0x3060:0x3070].split(b"\0")[0].decode()
print(f"{p}: Title '{name}', Author '{author}', Version '{version}', Icon {icon_sz} B "
      f"({'JPEG' if aset[icon_off:icon_off+2] == b'\xff\xd8' else '?'}), SHA-256 {hashlib.sha256(d).hexdigest()}")
