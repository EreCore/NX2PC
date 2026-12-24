#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Packs NX2PC's own files for the guest system into one blob that the
program carries (kernel/overlay.c writes it into the root file system at boot
when the disk's stamp differs). Sources:
  - rootfs-build/overlay/  (files, directories, symlinks; owner root)
  - guest programs compiled here for aarch64 Linux (GUEST_PROGRAMS below)
Format (little endian):
  b"NX2OVL1\\0", u32 count, 16 bytes version (hex of the content's SHA-256),
  then per entry: u8 type (1 dir, 2 file, 3 symlink), 3 bytes 0, u32 mode,
  u32 path length, u32 data length, path (absolute, no NUL), data.
Usage: make-overlay.py --out overlay.bin --build-dir DIR --cc GCC --sysroot ROOTFS SOURCE_DIR
"""
import argparse
import hashlib
import os
import struct
import subprocess
import sys

def _vulkan_inc_flags():
    candidates = [
        os.environ.get("NX2_VULKAN_INC", ""),
        "/usr/include",
        os.path.join(os.environ.get("DEVKITPRO", "/opt/devkitpro"), "portlibs/switch2/include"),
    ]
    for d in candidates:
        if d and os.path.isfile(os.path.join(d, "vulkan", "vulkan.h")):
            return ["-isystem", d]
    return []


# Our graphics libraries use their own functions, also in a program that is
# linked with the system's libGL.so.1 (the same names). And they stay when a
# program unloads them, as Mesa's do: games call them once more at their end.
GRAPHICS = ("-Wl,-Bsymbolic", "-Wl,-z,nodelete")

# (source, path in the guest, extra flags)
# Order matters: libgbm.so.1 & libGLESv2.so.2 are linked by libOpenGL.so.0 & libEGL.so.1.
GUEST_PROGRAMS = [
    ("gfx/guest/nx2-login1.c", "/usr/lib/nx2linux/nx2-login1", ["-lsystemd"]),
    ("gfx/guest/libvulkan_nx2.c", "/usr/lib/nx2linux/libvulkan_nx2.so", ["-shared", "-fPIC", "-pthread"]),
    ("gfx/guest/libgbm_nx2.c", "/usr/lib/nx2linux/gpu/libgbm.so.1",
     ["-shared", "-fPIC", "-pthread", *GRAPHICS, "-Wl,-soname,libgbm.so.1"]),
    ("gfx/guest/libglesv2_nx2.c", "/usr/lib/nx2linux/gpu/libGLESv2.so.2",
     ["-shared", "-fPIC", "-pthread", *GRAPHICS, "-Wl,-soname,libGLESv2.so.2"]),
    ("gfx/guest/libopengl_nx2.c", "/usr/lib/nx2linux/gpu/libOpenGL.so.0",
     ["-shared", "-fPIC", *GRAPHICS, "-Wl,-soname,libOpenGL.so.0", "-Wl,--no-as-needed",
      "-L{BUILD_DIR}", "-l:libGLESv2.so.2", "-Wl,-rpath,/usr/lib/nx2linux/gpu"]),
    ("gfx/guest/libegl_nx2.c", "/usr/lib/nx2linux/gpu/libEGL.so.1",
     ["-shared", "-fPIC", "-pthread", "-ldl", *GRAPHICS, "-Wl,-soname,libEGL.so.1",
      "-L{BUILD_DIR}", "-l:libGLESv2.so.2", "-l:libgbm.so.1", "-Wl,-rpath,/usr/lib/nx2linux/gpu"]),
    ("gfx/guest/nx2_gfx_probe.c", "/usr/lib/nx2linux/nx2-gfx-probe", ["-ldl"]),
    ("gfx/guest/libnx2_wlwait.c", "/usr/lib/nx2linux/libnx2_wlwait.so", ["-shared", "-fPIC", "-ldl"]),
    ("gfx/guest/libnx2_gtkicon.c", "/usr/lib/nx2linux/libnx2_gtkicon.so", ["-shared", "-fPIC", "-ldl"]),
    ("gfx/guest/libnx2_ffi.c", "/usr/lib/nx2linux/libnx2_ffi.so",
     ["-shared", "-fPIC", "-fvisibility=hidden", "-Wl,-soname,libnx2_ffi.so", "-ldl"]),
    ("gfx/guest/libasound_module_pcm_nx2.c", "/usr/lib/alsa-lib/libasound_module_pcm_nx2.so",
     ["-shared", "-fPIC", "-lasound"]),
    ("gfx/guest/libpipewire_module_nx2_router.c", "/usr/lib/pipewire-0.3/libpipewire-module-nx2-router.so",
     ["-shared", "-fPIC", "-isystem", "{SYSROOT}/usr/include/pipewire-0.3",
      "-isystem", "{SYSROOT}/usr/include/spa-0.2", "-lpipewire-0.3"]),
    ("gfx/guest/nx2_audio.c", "/usr/lib/nx2linux/bin/nx2-audio", ["-lasound", "-lm"]),
    ("gfx/guest/nx2_wifi.c", "/usr/lib/nx2linux/bin/nx2-wifi", []),
    ("gfx/guest/nx2_bt.c", "/usr/lib/nx2linux/bin/nx2-bt", []),
    ("gfx/guest/nx2_diag_save.c", "/usr/lib/nx2linux/bin/nx2-diag-save", []),
    ("gfx/guest/nx2_prof.c", "/usr/lib/nx2linux/bin/nx2-prof", []),
]

def functions_outside_code(path):
    """Names of functions in sections that are not executable. Calling one
    ends the whole host program on the console, without any message."""
    with open(path, "rb") as f:
        d = f.read()
    if d[:6] != b"\x7fELF\x02\x01":
        return []
    shoff, = struct.unpack_from("<Q", d, 40)
    entsize, count = struct.unpack_from("<HH", d, 58)
    sections = [struct.unpack_from("<IIQQQQIIQQ", d, shoff + i * entsize) for i in range(count)]
    bad = set()
    for s in sections:
        if s[1] not in (2, 11):   # SHT_SYMTAB, SHT_DYNSYM
            continue
        names = sections[s[6]][4]
        for o in range(s[4], s[4] + s[5], s[9]):
            name, info, _, shndx = struct.unpack_from("<IBBH", d, o)
            if info & 15 == 2 and 0 < shndx < count and not sections[shndx][2] & 4:   # STT_FUNC, SHF_EXECINSTR
                bad.add(d[names + name:d.index(b"\0", names + name)].decode())
    return sorted(bad)


def build_programs(src, build_dir, cc, sysroot, programs):
    os.makedirs(build_dir, exist_ok=True)
    out = []
    for source, guest, flags in programs:
        exe = os.path.join(build_dir, os.path.basename(guest))
        eff_flags = [f.replace("{BUILD_DIR}", build_dir).replace("{SYSROOT}", sysroot) for f in flags]
        cmd = [cc, "-O2", "-Wall", "--sysroot=" + sysroot, "-isystem", sysroot + "/usr/include",
               "-L" + sysroot + "/usr/lib", "-ffile-prefix-map=" + src + "=.",
               os.path.join(src, source), "-o", exe] + eff_flags
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode:
            sys.stderr.write(r.stdout + r.stderr)
            sys.exit("make-overlay: compiling %s failed" % source)
        bad = functions_outside_code(exe)
        if bad:
            sys.exit("make-overlay: %s: functions in a section that is not executable: %s" %
                     (guest, ", ".join(bad[:8])))
        out.append((exe, guest))
    return out


def walk_overlay(root, prefix=""):
    entries = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        rel = os.path.relpath(dirpath, root)
        guest_dir = (prefix or "/") if rel == "." else prefix + "/" + rel
        if rel != ".":
            entries.append((1, 0o755 if not os.path.islink(dirpath) else 0o777, guest_dir, b""))
        for name in sorted(filenames + [d for d in dirnames if os.path.islink(os.path.join(dirpath, d))]):
            p = os.path.join(dirpath, name)
            guest = os.path.join(guest_dir, name)
            if os.path.islink(p):
                entries.append((3, 0o777, guest, os.readlink(p).encode()))
            else:
                mode = os.stat(p).st_mode & 0o7777
                with open(p, "rb") as f:
                    entries.append((2, mode, guest, f.read()))
    return entries


def runtime_file(entry):
    """Leave development notes in the source tree, retaining license headers."""
    kind, mode, path, data = entry
    if kind != 2 or b"\0" in data or not path.endswith((".js", ".sh", ".conf", ".desktop",
                                                         ".profile", ".service", "rc")) and "/bin/" not in path:
        return entry
    marker = b"//" if path.endswith(".js") else b"#"
    lines = (line for line in data.splitlines(keepends=True)
             if not line.lstrip().startswith(marker) or line.startswith(b"#!")
             or any(token in line.lower() for token in (b"spdx", b"copyright", b"license")))
    return kind, mode, path, b"".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--cc", required=True)
    ap.add_argument("--sysroot", required=True)
    ap.add_argument("--softpipe", help="private Mesa installation from tools/build-mesa-softpipe.sh")
    ap.add_argument("source")
    a = ap.parse_args()
    src = os.path.abspath(a.source)
    entries = walk_overlay(os.path.join(src, "rootfs-build", "overlay"))
    entries = [runtime_file(entry) for entry in entries]
    ver_file = os.path.join(src, "VERSION")
    if os.path.isfile(ver_file):
        with open(ver_file, "rb") as f:
            entries.append((2, 0o644, "/usr/lib/nx2linux/VERSION", b"NX2PC " + f.read().strip() + b"\n"))
    if a.softpipe:
        required = ("lib/libgbm.so.1", "lib/libEGL_mesa.so.0", "lib/libGLX_mesa.so.0",
                    "lib/dri/kms_swrast_dri.so", "lib/dri/swrast_dri.so", "lib/gbm/dri_gbm.so")
        for name in required:
            if not os.path.isfile(os.path.join(a.softpipe, name)):
                ap.error(f"softpipe installation is missing {name}")
        entries.extend(walk_overlay(a.softpipe, "/usr/lib/nx2linux/mesa"))
    entries.append((2, 0o644, "/usr/lib/nx2linux/mesa.enabled", b"1\n" if a.softpipe else b"0\n"))
    entries.append((1, 0o755, "/usr/lib/nx2linux/gpu", b""))
    entries.append((1, 0o755, "/usr/lib/alsa-lib", b""))
    entries.append((1, 0o755, "/usr/lib/pipewire-0.3", b""))
    entries.append((1, 0o755, "/usr/bin", b""))
    entries.append((1, 0o755, "/usr/local", b""))
    entries.append((1, 0o755, "/usr/local/bin", b""))
    progs = list(GUEST_PROGRAMS)
    for exe, guest in build_programs(src, a.build_dir, a.cc, a.sysroot, progs):
        with open(exe, "rb") as f:
            entries.append((2, 0o755, guest, f.read()))
    links = [
        ("/usr/lib/nx2linux/gpu/libgbm.so", "libgbm.so.1"),
        ("/usr/lib/nx2linux/gpu/libGLESv2.so", "libGLESv2.so.2"),
        ("/usr/lib/nx2linux/gpu/libOpenGL.so", "libOpenGL.so.0"),
        ("/usr/lib/nx2linux/gpu/libEGL.so", "libEGL.so.1"),
        ("/usr/local/bin/nx2-audio", "/usr/lib/nx2linux/bin/nx2-audio"),
        ("/usr/local/bin/nx2-wifi", "/usr/lib/nx2linux/bin/nx2-wifi"),
        ("/usr/local/bin/nx2-bt", "/usr/lib/nx2linux/bin/nx2-bt"),
        ("/usr/local/bin/nx2-diag-save", "/usr/lib/nx2linux/bin/nx2-diag-save"),
        ("/usr/local/bin/nx2-prof", "/usr/lib/nx2linux/bin/nx2-prof"),
        ("/usr/bin/nx2-audio", "/usr/lib/nx2linux/bin/nx2-audio"),
        ("/usr/bin/nx2-wifi", "/usr/lib/nx2linux/bin/nx2-wifi"),
        ("/usr/bin/nx2-bt", "/usr/lib/nx2linux/bin/nx2-bt"),
        ("/usr/bin/nx2-diag-save", "/usr/lib/nx2linux/bin/nx2-diag-save"),
        ("/usr/bin/nx2-prof", "/usr/lib/nx2linux/bin/nx2-prof"),
    ]
    for link, target in links:
        entries.append((3, 0o777, link, target.encode()))
    # directories first (parents before children), then the rest in path order
    entries.sort(key=lambda e: (e[0] != 1, e[2]))
    h = hashlib.sha256()
    body = b""
    for t, mode, path, data in entries:
        p = path.encode()
        rec = struct.pack("<B3xIII", t, mode, len(p), len(data)) + p + data
        h.update(rec)
        body += rec
    version = h.hexdigest()[:16].encode()
    blob = b"NX2OVL1\0" + struct.pack("<I", len(entries)) + version + body
    tmp = a.out + ".part"
    with open(tmp, "wb") as f:
        f.write(blob)
    os.replace(tmp, a.out)
    files = sum(1 for e in entries if e[0] == 2)
    print("make-overlay: %d entries (%d files), %d KiB, version %s" % (len(entries), files, len(blob) >> 10,
                                                                      version.decode()))


if __name__ == "__main__":
    main()
