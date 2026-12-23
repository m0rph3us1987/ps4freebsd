#!/usr/bin/env bash
# Cross-build the PS4 Radeon stack against this FreeBSD 15 kernel tree.
set -euo pipefail

src=$(cd -- "$(dirname -- "$0")/../.." && pwd)
freebsd_dir=$(cd -- "$src/.." && pwd)
drm_dir="$freebsd_dir/drm-kmod"
obj_root="$freebsd_dir/freebsd-obj-15"
llvm_bin=${LLVM_BIN:-"$HOME/.local/opt/llvm-21.1.8/bin"}
bmake="$obj_root/bmake-install/bin/bmake"
stage="$obj_root/sys/PS4/modules"
base_obj="${MAKEOBJDIRPREFIX:-/tmp/ps4-drm-obj}$src/amd64.amd64/sys/modules"

for tool in clang ld.lld llvm-objcopy llvm-nm llvm-ar llvm-ranlib; do
    test -x "$llvm_bin/$tool" || { echo "Missing $llvm_bin/$tool" >&2; exit 1; }
done
test -x "$bmake" || { echo "Missing $bmake" >&2; exit 1; }
mkdir -p "${MAKEOBJDIRPREFIX:-/tmp/ps4-drm-obj}" "$stage"
export PATH="$llvm_bin:$PATH" MACHINE=amd64 MACHINE_ARCH=amd64
export CC=clang LD=ld.lld OBJCOPY=llvm-objcopy NM=llvm-nm AR=llvm-ar RANLIB=llvm-ranlib
export MAKEOBJDIRPREFIX=${MAKEOBJDIRPREFIX:-/tmp/ps4-drm-obj}
export CFLAGS="--target=x86_64-unknown-freebsd15.2 -I$src/include -Wno-error=visibility"

common=(-m "$src/share/mk" SYSDIR="$src/sys" SRCTOP="$src")
for mod in agp backlight i2c/iicbus i2c/iicbb firmware linuxkpi lindebugfs; do
    "$bmake" "${common[@]}" -C "$src/sys/modules/$mod" \
        AWK="$obj_root${src}/amd64.amd64/tmp/legacy/bin/awk" \
        XARGS="$obj_root${src}/amd64.amd64/tmp/legacy/bin/xargs" -j"${JOBS:-8}"
done
"$bmake" "${common[@]}" -C "$drm_dir" \
    'KMODS=dmabuf ttm drm radeon' -j"${JOBS:-8}"
"$bmake" "${common[@]}" -C "$drm_dir/linuxkpi_video" -j"${JOBS:-8}"

for mod in agp backlight i2c/iicbus i2c/iicbb firmware linuxkpi lindebugfs; do
    install -m 0644 "$base_obj/$mod/${mod##*/}.ko" "$stage/"
done
for pair in dmabuf:dmabuf ttm:ttm drm:drm radeon:radeonkms linuxkpi_video:linuxkpi_video; do
    dir=${pair%%:*}
    mod=${pair#*:}
    install -m 0644 "$drm_dir/$dir/$mod.ko" "$stage/"
done
printf 'Staged PS4 DRM modules in %s\n' "$stage"
