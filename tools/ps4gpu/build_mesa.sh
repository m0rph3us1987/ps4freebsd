#!/bin/sh
#
# Build Mesa for the PS4 with the Liverpool GPU (PCI 1002:9920) support.
#
# The Mesa source tree is expected in /usr/src/mesa (or SRC_DIR below), the
# patch is applied on top of it and the result is built in build/.
#
# Requirements on the PS4: meson ninja cmake bison flex pkgconf
# py312-mako py312-yaml and llvm19 (the R600 LLVM backend is still needed
# for GCN1).
set -eux

SRC_DIR=${SRC_DIR:-/usr/src/mesa}
BUILD_DIR=${BUILD_DIR:-$SRC_DIR/build}
PATCH=${PATCH:-$(dirname "$0")/mesa-ps4-liverpool.patch}
JOBS=${JOBS:-3}

export PATH=/usr/local/llvm19/bin:$PATH
export LLVM_CONFIG=/usr/local/llvm19/bin/llvm-config
export CC=clang
export CXX=clang++
export PYTHON=${PYTHON:-/usr/local/bin/python3.12}

cd "$SRC_DIR"

# The PS4 clock is unreliable, so make sure the edited files are newer than
# the objects (ninja would otherwise consider them up to date).
if ! grep -q "0x9920, ARUBA" include/pci_ids/radeonsi_pci_ids.h; then
	patch -p1 < "$PATCH"
fi

touch -t 203001010000 include/pci_ids/radeonsi_pci_ids.h \
	src/amd/common/amd_family.c \
	src/gallium/winsys/radeon/drm/radeon_drm_winsys.c

meson setup "$BUILD_DIR" \
	--prefix=/usr/local \
	--libdir=lib \
	--buildtype=release \
	-Dplatforms=x11 \
	-Dgallium-drivers=llvmpipe,r300,r600,radeonsi \
	-Dvulkan-drivers= \
	-Dglx=dri \
	-Degl=enabled \
	-Dgbm=enabled \
	-Dgles1=enabled \
	-Dgles2=enabled \
	-Dglvnd=disabled \
	-Dvalgrind=disabled \
	-Dlmsensors=disabled \
	-Dbuild-tests=false \
	-Dtools= \
	-Dandroid-libbacktrace=disabled \
	-Dmicrosoft-clc=disabled || true

ninja -C "$BUILD_DIR" -j "$JOBS"

echo "Mesa build finished: $BUILD_DIR"
