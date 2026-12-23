#!/bin/sh
#
# Install the Mesa build (see build_mesa.sh) over the pkg installed one.
#
# Only the gallium runtime and the DRI shims of the drivers we care about
# are copied, so the rest of the system installation stays untouched.
set -eux

BUILD_DIR=${BUILD_DIR:-/usr/src/mesa/build}
STAGE=${STAGE:-/tmp/mesa-stage}
PREFIX=${PREFIX:-/usr/local}

rm -rf "$STAGE"
DESTDIR="$STAGE" ninja -C "$BUILD_DIR" install

cp -f "$STAGE/usr/local/lib/libgallium-26.2.2.so" "$PREFIX/lib/"
for f in libEGL_mesa.so.0 libGLX_mesa.so.0 libgbm.so.1; do
	[ -f "$STAGE/usr/local/lib/$f" ] && cp -f "$STAGE/usr/local/lib/$f" "$PREFIX/lib/" || true
done
for f in radeonsi_dri.so r600_dri.so r300_dri.so swrast_dri.so kms_swrast_dri.so; do
	[ -f "$STAGE/usr/local/lib/dri/$f" ] && cp -f "$STAGE/usr/local/lib/dri/$f" "$PREFIX/lib/dri/" || true
done

ls -l "$PREFIX/lib/libgallium-26.2.2.so" "$PREFIX/lib/dri/radeonsi_dri.so"
echo "Mesa installed"
