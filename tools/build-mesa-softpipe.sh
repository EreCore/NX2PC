#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build a private ARM64 software Mesa for KWin. The standard guest Mesa is
# independent. --stock uses the same build options without the cache patch.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
version=26.3.1
prefix=/usr/lib/nx2linux/mesa
patch=$root/rootfs-build/mesa/softpipe-lazy-texture-cache.patch
case ${1:-} in
  '') build_id=$(sha256sum "$patch" | cut -c1-16) ;;
  --stock) build_id=stock ;;
  *) echo "Usage: $0 [--stock]" >&2; exit 2 ;;
esac
work=$root/cache/mesa-softpipe-$version-$build_id
archive=$root/cache/src/mesa-$version.tar.xz
src=$work/mesa-$version
build=$work/build
mkdir -p "$work" "$root/cache/src" "$root/cache/tmp"
export TMPDIR=$root/cache/tmp
export PATH=$root/toolchain/host/usr/bin:$PATH

if [[ ! -s $archive ]]; then
  curl -fsSL "https://archive.mesa3d.org/mesa-$version.tar.xz" -o "$archive.part"
  mv "$archive.part" "$archive"
fi
printf '%s  %s\n' 4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961 "$archive" | sha256sum -c -
if [[ ! -d $src ]]; then
  tar -xf "$archive" -C "$work"
fi
if [[ $build_id != stock && ! -f $work/patched ]]; then
  patch --directory="$src" --strip=1 --forward < "$patch"
  touch "$work/patched"
fi
protocols=$src/subprojects/packagecache/wayland-protocols-1.49.tar.xz
if [[ ! -s $protocols ]]; then
  mkdir -p "$(dirname "$protocols")"
  curl -fsSL https://gitlab.freedesktop.org/wayland/wayland-protocols/-/releases/1.49/downloads/wayland-protocols-1.49.tar.xz \
    -o "$protocols.part"
  mv "$protocols.part" "$protocols"
fi
printf '%s  %s\n' ec4c8f74942d6dff7ace8b4ce4764f0ef9ff618a935d974ea77edee2ad240b14 "$protocols" | sha256sum -c -

cat > "$work/aarch64.ini" <<EOF
[binaries]
c = ['aarch64-linux-gnu-gcc', '--sysroot=$root/rootfs']
cpp = ['aarch64-linux-gnu-g++', '--sysroot=$root/rootfs']
ar = 'aarch64-linux-gnu-gcc-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = 'pkg-config'
[properties]
sys_root = '$root/rootfs'
pkg_config_libdir = ['$root/rootfs/usr/lib/pkgconfig', '$root/rootfs/usr/share/pkgconfig']
needs_exe_wrapper = true
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[built-in options]
c_args = ['-isystem', '$root/rootfs/usr/include']
cpp_args = ['-isystem', '$root/rootfs/usr/include']
c_link_args = ['-L$root/rootfs/usr/lib', '-Wl,-rpath-link,$root/rootfs/usr/lib']
cpp_link_args = ['-L$root/rootfs/usr/lib', '-Wl,-rpath-link,$root/rootfs/usr/lib']
EOF
if [[ ! -f $build/build.ninja ]]; then
  meson setup "$build" "$src" --cross-file "$work/aarch64.ini" --prefix="$prefix" --libdir=lib \
    --buildtype=release --wrap-mode=nodownload -Dauto_features=disabled -Dplatforms=x11,wayland \
    -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dllvm=disabled -Degl=enabled -Dgbm=enabled \
    -Dgles1=enabled -Dgles2=enabled -Dglx=dri -Dglvnd=enabled -Dexpat=enabled -Dzstd=enabled -Dvideo-codecs=
fi
meson compile -C "$build" -j "${JOBS:-4}"
DESTDIR=$work/install meson install -C "$build" --no-rebuild --strip
cp "$src/docs/license.rst" "$work/install$prefix/mesa-license.rst"
cp "$src/licenses/MIT" "$work/install$prefix/mesa-license-MIT.txt"
printf 'NX2_MESA_SOFTPIPE_DIR=%s\n' "$work/install$prefix"
