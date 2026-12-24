#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Recovers the wire format of Wayland interfaces from a built aarch64 ELF
(the wl_interface / wl_message tables that wayland-scanner generated into
it) and writes protocol XML for wayland-scanner.

NX2Linux has no internet access in its build and the Arch rootfs carries no
protocol XML for wlr-layer-shell or input-method-v1. KWin 6.8's own server
code (libkwin.so) contains the exact tables it implements, so the client
code generated from this XML is wire-compatible with the compositor the OSK
talks to. Names of arguments are not part of the tables; the optional
--names file (interface.message = arg,arg,...) supplies readable ones.

  extract-wl-interfaces.py LIB PROTOCOL_NAME IFACE[,IFACE...] [--names FILE] > out.xml

Layout (LP64): struct wl_interface { const char *name; int version;
int method_count; const struct wl_message *methods; int event_count;
const struct wl_message *events; }  -- 40 bytes
struct wl_message { const char *name; const char *signature;
const struct wl_interface **types; } -- 24 bytes
Pointers in a PIC library are R_AARCH64_RELATIVE relocations (addend =
target address); the file holds 0 at those places.
"""
import re
import struct
import subprocess
import sys
from xml.sax.saxutils import escape


class Elf:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        self.loads = []
        out = subprocess.run(["readelf", "-lW", path], capture_output=True, text=True, check=True).stdout
        for line in out.splitlines():
            f = line.split()
            if f and f[0] == "LOAD":
                off, va, filesz = int(f[1], 16), int(f[2], 16), int(f[4], 16)
                self.loads.append((va, off, filesz))
        self.rel = {}
        out = subprocess.run(["readelf", "-rW", path], capture_output=True, text=True, check=True).stdout
        for line in out.splitlines():
            f = line.split()
            if len(f) >= 4 and f[2] == "R_AARCH64_RELATIVE":
                self.rel[int(f[0], 16)] = int(f[3], 16)
        self.by_target = {}
        for where, target in self.rel.items():
            self.by_target.setdefault(target, []).append(where)

    def off(self, va):
        for base, off, size in self.loads:
            if base <= va < base + size:
                return off + va - base
        raise KeyError(hex(va))

    def u32(self, va):
        return struct.unpack_from("<I", self.data, self.off(va))[0]

    def ptr(self, va):
        if va in self.rel:
            return self.rel[va]
        return struct.unpack_from("<Q", self.data, self.off(va))[0]

    def cstr(self, va):
        o = self.off(va)
        return self.data[o:self.data.index(b"\0", o)].decode()

    def find_string(self, s):
        needle = b"\0" + s.encode() + b"\0"
        hits, start = [], 0
        while True:
            i = self.data.find(needle, start)
            if i < 0:
                return hits
            hits.append(i + 1)
            start = i + 1

    def va_of_off(self, off):
        for base, foff, size in self.loads:
            if foff <= off < foff + size:
                return base + off - foff
        return None

    def interface(self, name):
        """address of the wl_interface whose name field points to NAME"""
        for off in self.find_string(name):
            va = self.va_of_off(off)
            for where in self.by_target.get(va, []):
                try:
                    version, nm = self.u32(where + 8), self.u32(where + 12)
                    ne = self.u32(where + 24)
                except KeyError:
                    continue
                if 0 < version < 100 and nm < 64 and ne < 64 and (nm == 0 or where + 16 in self.rel):
                    return where
        raise SystemExit(f"interface {name} not found")

    def messages(self, addr, count):
        out = []
        for i in range(count):
            m = addr + i * 24
            name, sig = self.cstr(self.ptr(m)), self.cstr(self.ptr(m + 8))
            types_va = self.ptr(m + 16)
            out.append((name, sig, types_va))
        return out

    def type_name(self, types_va, index):
        p = self.ptr(types_va + 8 * index) if types_va else 0
        return self.cstr(self.ptr(p)) if p else None


TYPES = {"i": "int", "u": "uint", "f": "fixed", "s": "string", "o": "object", "n": "new_id", "a": "array",
         "h": "fd"}


def args_of(elf, sig, types_va, names):
    m = re.match(r"\d*", sig)
    since = m.group(0) if m else ""
    rest = sig[len(since):]
    args, i, nullable = [], 0, False
    for ch in rest:
        if ch == "?":
            nullable = True
            continue
        kind = TYPES[ch]
        iface = elf.type_name(types_va, i) if kind in ("object", "new_id") else None
        n = names[len(args)] if len(args) < len(names) else f"arg{len(args)}"
        args.append((n, kind, iface, nullable))
        nullable = False
        i += 1
    return (int(since) if since else None), args


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    lib, proto, ifaces = sys.argv[1], sys.argv[2], sys.argv[3].split(",")
    names = {}
    if "--names" in sys.argv:
        for line in open(sys.argv[sys.argv.index("--names") + 1]):
            line = line.split("#", 1)[0].strip()
            if "=" in line:
                k, v = line.split("=", 1)
                names[k.strip()] = [a.strip() for a in v.split(",") if a.strip()]
    elf = Elf(lib)
    print('<?xml version="1.0" encoding="UTF-8"?>')
    print(f'<!-- wire format recovered from {lib.split("/")[-1]} by extract-wl-interfaces.py '
          f'(NX2Linux); see the upstream protocol for its documentation and copyright -->')
    print(f'<protocol name="{proto}">')
    for name in ifaces:
        addr = elf.interface(name)
        version = elf.u32(addr + 8)
        print(f'  <interface name="{name}" version="{version}">')
        for kind, cnt_off, ptr_off in (("request", 12, 16), ("event", 24, 32)):
            count = elf.u32(addr + cnt_off)
            if not count:
                continue
            for mname, sig, types_va in elf.messages(elf.ptr(addr + ptr_off), count):
                since, args = args_of(elf, sig, types_va, names.get(f"{name}.{mname}", []))
                attrs = f' name="{mname}"'
                if kind == "request" and mname == "destroy" and not args:
                    attrs += ' type="destructor"'
                if since and since > 1:
                    attrs += f' since="{since}"'
                if not args:
                    print(f"    <{kind}{attrs}/>")
                    continue
                print(f"    <{kind}{attrs}>")
                for an, at, ai, nul in args:
                    a = f'      <arg name="{escape(an)}" type="{at}"'
                    if ai:
                        a += f' interface="{ai}"'
                    if nul:
                        a += ' allow-null="true"'
                    print(a + "/>")
                print(f"    </{kind}>")
        print("  </interface>")
    print("</protocol>")


if __name__ == "__main__":
    main()
