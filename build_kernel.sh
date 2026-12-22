#!/usr/bin/env bash
# Cross-build an amd64 kernel on Linux using an existing LLVM installation.
set -euo pipefail

src=$(cd -- "$(dirname -- "$0")" && pwd)
llvm_bin=${LLVM_BIN:-"$HOME/.local/opt/llvm-21.1.8/bin"}
export MAKEOBJDIRPREFIX=${MAKEOBJDIRPREFIX:-"${src%/*}/freebsd-obj-15"}
kernconf=${KERNCONF:-PS4}
jobs=${JOBS:-$(nproc)}

case "$kernconf" in
    GENERIC|PS4) ;;
    *) printf 'Unsupported KERNCONF %s\n' "$kernconf" >&2; exit 2 ;;
esac
for tool in clang clang++ clang-cpp ld.lld llvm-ar llvm-nm llvm-objcopy llvm-ranlib llvm-size llvm-strings llvm-strip; do
    if [[ ! -x "$llvm_bin/$tool" ]]; then
        printf 'LLVM executable missing at %s/%s\n' "$llvm_bin" "$tool" >&2
        exit 1
    fi
done
llvm_bin=$(cd -- "$llvm_bin" && pwd)

mkdir -p "$MAKEOBJDIRPREFIX"
MAKEOBJDIRPREFIX=$(cd -- "$MAKEOBJDIRPREFIX" && pwd)
export XAR="$llvm_bin/llvm-ar" XNM="$llvm_bin/llvm-nm"
export XOBJCOPY="$llvm_bin/llvm-objcopy" XRANLIB="$llvm_bin/llvm-ranlib"
export XSIZE="$llvm_bin/llvm-size" XSTRINGS="$llvm_bin/llvm-strings"
export XSTRIPBIN="$llvm_bin/llvm-strip"

build=(python3 "$src/tools/build/make.py" --cross-bindir="$llvm_bin"
    --no-clean -j "$jobs" TARGET=amd64 TARGET_ARCH=amd64
    -DWITHOUT_CLANG_BOOTSTRAP -DNO_CROSS_ARCHIVE_TOOLS)
kernel_args=(KERNCONF="$kernconf" -DNO_MODULES)
default_mfs="${src%/*}/ps4-rootfs/md_root.img"
if [[ "$kernconf" == PS4 && -z ${MFS_IMAGE+x} && -f "$default_mfs" ]]; then
    MFS_IMAGE="$default_mfs"
fi
if [[ -n ${MFS_IMAGE:-} && "${MFS_IMAGE}" != "none" ]]; then
    if [[ ! -f "$MFS_IMAGE" ]]; then
        printf 'Memory disk image not found at %s\n' "$MFS_IMAGE" >&2
        exit 1
    fi
    kernel_args+=(MFS_IMAGE="$(realpath -- "$MFS_IMAGE")")
fi

"${build[@]}" kernel-toolchain
"${build[@]}" "${kernel_args[@]}" buildkernel

obj="$MAKEOBJDIRPREFIX$src/amd64.amd64/sys/$kernconf"
stage="$MAKEOBJDIRPREFIX/sys/$kernconf"
mkdir -p -- "$stage"
if [[ "$kernconf" == PS4 ]]; then
    cp -- "$obj/kernel" "$obj/kernel.image"
    cp -- "$obj/kernel.image" "$stage/kernel.image"
fi
cp -- "$obj/kernel" "$stage/kernel"
printf 'Kernel artifacts in %s (staged in %s)\n' "$obj" "$stage"
