#!/bin/sh
#
# setup.sh - install host dependencies needed to build the FreeBSD kernel
#            (sys/amd64, GENERIC) from this source tree on a Linux host.
#
# Run as root:   sudo ./setup.sh
#
# Why each package is needed:
#   bmake       NetBSD make. The FreeBSD build system requires bmake; GNU make
#               cannot parse these makefiles.
#   bison/flex  The config(8) tool in usr.sbin/config is generated from
#               config.y (yacc) and lang.l (lex).
#   gawk        The kernel build uses awk scripts (makeobjops.awk,
#               vnode_if.awk, kmod_syms.awk, newvers.sh).
#   byacc       BSD yacc flavour used by some scripts.
#   binutils    ar/ranlib/nm/objcopy/size used by the kernel link step.
#   lld         Alternative linker (lld) if GNU ld cannot handle the
#               FreeBSD linker script.
#   mtree      Used by some build helpers for file manifests.
#   gawk/awk    awk default.
#
set -e

export DEBIAN_FRONTEND=noninteractive

echo "==> Installing build dependencies (apt)"
apt-get update
apt-get install -y --no-install-recommends \
    build-essential \
    bmake \
    bison \
    flex \
    gawk \
    byacc \
    binutils \
    lld \
    llvm \
    mtree \
    python3 \
    rsync \
    cpio \
    file \
    xz-utils \
    ca-certificates \
    curl

echo
echo "==> Versions"
for t in bmake bison flex gawk byacc ld objcopy nm size gcc clang; do
    if command -v "$t" >/dev/null 2>&1; then
        printf '  %-10s %s\n' "$t" "$(command -v "$t")"
    else
        printf '  %-10s MISSING\n' "$t"
    fi
done

echo
echo "==> bmake version"
bmake -V MAKE_VERSION 2>/dev/null || true

cat <<'EOF'

Setup complete.

Next, build the kernel:

    ./build_kernel.sh

EOF
