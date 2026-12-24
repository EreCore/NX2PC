#!/bin/bash
# Builds LKL (upstream lkl/linux, toolchain/src/lkl) as one relocatable object
# for aarch64, with NX2PC's config fragment. Output: build-lkl/lkl.o
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/toolchain/src/lkl
OUT=$ROOT/build-lkl
JOBS=${JOBS:-4}
export PATH=$ROOT/toolchain/host/usr/bin:$PATH
mkdir -p "$OUT"
# NX2PC's patches to upstream LKL (kernel/patches), applied once
for p in "$ROOT"/kernel/patches/*.patch; do
  if git -C "$SRC" apply --reverse --check "$p" 2>/dev/null; then continue; fi
  git -C "$SRC" apply "$p" && echo "Patch applied: $(basename "$p")"
done
K="ARCH=lkl CROSS_COMPILE=aarch64-linux-gnu- O=$OUT"
make -C "$SRC" $K defconfig
"$SRC/scripts/kconfig/merge_config.sh" -m -O "$OUT" "$OUT/.config" "$ROOT/kernel/nx2linux.config"
make -C "$SRC" $K olddefconfig
make -C "$SRC" $K -j"$JOBS" KCFLAGS="-fPIE -mcpu=cortex-a78c+crypto" 2>&1 | tail -20; [ "${PIPESTATUS[0]}" = 0 ] || exit 1
# LKL's own step: lkl.o with the kernel's symbols prefixed and only the
# entry points global, plus the lkl.h/lkl_host.h headers.
make -C "$SRC" $K install INSTALL_PATH="$OUT/install" >/dev/null
ls -la "$OUT/install/lib/lkl.o"
# report the options that the fragment asked for but the kernel did not take
while IFS= read -r l; do
  case "$l" in CONFIG_*=*) k=${l%%=*}; v=${l#*=};
    got=$(grep -E "^$k=|^# $k is not set" "$OUT/.config" || true)
    if [ "$v" = n ]; then [[ "$got" == "# $k is not set" || -z "$got" ]] || echo "IGNORED: $l ($got)";
    else [ "$got" = "$k=$v" ] || echo "IGNORED: $l (${got:-missing})"; fi;;
  esac
done < "$ROOT/kernel/nx2linux.config"
