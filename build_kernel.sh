#!/bin/sh
#
# build_kernel.sh - build the FreeBSD kernel (sys/amd64) from this
#                   source tree on a Linux host.
#
# Usage:
#     ./build_kernel.sh                 # build with KERNCONF=GENERIC
#     KERNCONF=PS4 ./build_kernel.sh    # build the PS4 kernel
#     KERNCONF=PS4 UART_BASE=0xC890E000 ./build_kernel.sh
#     MAKEOBJDIRPREFIX=~/freebsd-obj ./build_kernel.sh
#
# Requirements: see setup.sh (bmake, bison, flex, gawk, byacc, binutils, ...).
# The tree also ships self contained copies of the tools that are not
# available on a stock Linux host in hostbuild/tools/bin (bmake, byacc and
# gawk); they are used when the host does not provide them.
#
# This tree is FreeBSD stable/9 (9.3).  It predates the unified
# tools/build/make.py build system (FreeBSD 11 and later), so the kernel is
# built with the tree's own configuration flow:
#
#     config(8)  ->  <objdir>/Makefile, opt_*.h, hints.c, env.c
#     make(1)    ->  objects + link
#
# A few host-side adjustments are needed to run that flow on Linux; they are
# all kept in hostbuild/ and applied here without touching the source tree:
#
#   * config(8) is rebuilt for the host (it needs BSD sbuf()/queue macros and
#     strlcpy()/strlcat(), which glibc does not provide).
#   * file2c(1), uudecode(1) and a BSD yacc are provided as host tools.
#   * The kernel is compiled with -D__FreeBSD__ (FreeBSD's own compiler
#     predefines it and the headers depend on it).
#   * The link uses GNU ld with a GNU-compatible copy of the amd64 linker
#     script (FreeBSD's ld(1) has builtins GNU ld does not know).
#   * Loadable modules are not built: this tree has no elf2kld(1).
#
# The build produces, next to the object directory:
#
#   kernel          linked kernel with the symbol table
#   kernel.debug    linked kernel with debug information
#   kernel.symbols  separate debug information for kernel.debug
#   kernel.image    fully stripped image for the device
#   kernel.manifest entry point, image digest and load information
#
set -e

SRCTOP=$(cd "$(dirname "$0")" && pwd)
HOSTBUILD="$SRCTOP/hostbuild"
HOSTTOOLS="$HOSTBUILD/tools/bin"

KERNCONF=${KERNCONF:-GENERIC}
MAKEOBJDIRPREFIX=${MAKEOBJDIRPREFIX:-$HOME/freebsd-obj}
OBJROOT="$MAKEOBJDIRPREFIX/sys"
OBJDIR="$OBJROOT/$KERNCONF"
TOOLDIR="$OBJROOT/hosttools"
CONFDIR="$SRCTOP/sys/amd64/conf"

# The PS4 UART register window.  AEOLIA (PS4) is at 0xD0340000, BAIKAL
# (PS4 Pro) at 0xC890E000; see sys/dev/uart/uart_bus_ps4.c.
UART_BASE=${UART_BASE:-}

export PATH="$HOSTTOOLS:$PATH"

BMAKE=${BMAKE:-bmake}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 1)}

echo "==> source tree : $SRCTOP"
echo "==> kernel conf : $KERNCONF"
echo "==> object dir  : $OBJDIR"

for t in $BMAKE gcc bison flex awk byacc nm objcopy size; do
	if ! command -v "$t" >/dev/null 2>&1; then
		echo "ERROR: missing '$t' - run: sudo ./setup.sh" >&2
		exit 1
	fi
done

mkdir -p "$OBJDIR" "$TOOLDIR"

##########################################################################
# 1. Host tools
##########################################################################
echo
echo "==> building host tools (config, file2c, uudecode, yacc wrappers)"

# BSD yacc (byacc) is required: the aicasm grammar does not build with the
# GNU bison compatible yacc.
cat > "$TOOLDIR/yacc" <<EOF
#!/bin/sh
exec $(command -v byacc) "\$@"
EOF
chmod +x "$TOOLDIR/yacc"

cp "$HOSTBUILD/fbsd-cc" "$HOSTBUILD/fbsd-ld" "$HOSTBUILD/file2c" \
   "$HOSTBUILD/uudecode" "$TOOLDIR/"
chmod +x "$TOOLDIR/fbsd-cc" "$TOOLDIR/fbsd-ld" "$TOOLDIR/file2c" \
	 "$TOOLDIR/uudecode"

# config(8) for the host
CFGBUILD="$TOOLDIR/config-build"
rm -rf "$CFGBUILD"
mkdir -p "$CFGBUILD"
cp "$SRCTOP/usr.sbin/config/"*.c "$SRCTOP/usr.sbin/config/"*.h \
   "$SRCTOP/usr.sbin/config/"*.y "$SRCTOP/usr.sbin/config/"*.l \
   "$SRCTOP/usr.sbin/config/kernconf.tmpl" "$CFGBUILD/"
cp "$HOSTBUILD/compat.c" "$HOSTBUILD/compat.h" "$CFGBUILD/"

(cd "$CFGBUILD" && \
	bison -y -d config.y && \
	flex -o lex.c lang.l && \
	od -An -v -tu1 kernconf.tmpl | \
	awk '{for(i=1;i<=NF;i++) printf "0x%02x,\n", $i}' > kernconf.bytes && \
	{ printf 'char kernconfstr[] = {\n'; cat kernconf.bytes; \
	  printf '0x00\n};\n'; } > kernconf.c && \
	gcc -O2 -fcommon -D_GNU_SOURCE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -o config \
		-I "$HOSTBUILD/shim" -I . -include compat.h \
		main.c mkmakefile.c mkheaders.c mkoptions.c \
		y.tab.c lex.c kernconf.c compat.c)

cp "$CFGBUILD/config" "$TOOLDIR/config"

echo "    config: $("$TOOLDIR/config" -V)"

##########################################################################
# 2. Configure the kernel
##########################################################################
echo
echo "==> configuring kernel ($KERNCONF)"
cd "$CONFDIR"
"$TOOLDIR/config" -d "$OBJDIR" -I "$CONFDIR" "$CONFDIR/$KERNCONF"

# aicasm wants <db.h> on BSD systems; provide the equivalent on Linux.
cp "$HOSTBUILD/db_185.h" "$OBJDIR/db_185.h"
# GNU ld compatible linker script.
cp "$HOSTBUILD/ldscript.gnu" "$OBJDIR/ldscript.gnu"

##########################################################################
# 3. Build
##########################################################################
echo
echo "==> building kernel"
cd "$OBJDIR"

UARTDEF=""
if [ -n "$UART_BASE" ]; then
	UARTDEF="-DPS4_UART_BASE=$UART_BASE"
	echo "==> PS4 UART base: $UART_BASE"
fi

# The early console of the PS4 (amd64/amd64/ps4_console.c): the UART of the
# console is written directly until the console of the kernel is attached, so
# that the boot of the kernel can be followed.
if [ "$KERNCONF" = "PS4" ]; then
	UARTDEF="$UARTDEF -DPS4_EARLY_CONSOLE"

	# The files that depend on the PS4 defines have to be recompiled when
	# the defines change: an incremental build does not see a change of
	# the flags of the compiler.
	touch "$SRCTOP/sys/kern/subr_prf.c" "$SRCTOP/sys/amd64/amd64/pmap.c"
fi

PATH="$TOOLDIR:$PATH" \
MAKESYSPATH="$SRCTOP/share/mk" \
	"$BMAKE" -j "$JOBS" \
	CC="$TOOLDIR/fbsd-cc" \
	LD="$TOOLDIR/fbsd-ld" \
	LDSCRIPT="$OBJDIR/ldscript.gnu" \
	COMPILER_TYPE=gcc \
	MK_FORMAT_EXTENSIONS=no \
	MK_CTF=no \
	WERROR= \
	WARNS=0 \
	NO_MODULES=1 \
	COPTFLAGS="-O2 -frename-registers -pipe -fno-pie -fno-PIC -D__FreeBSD__ -U__linux__ -U_LINUX -D__FreeBSD_cc_version=0 -fcommon $UARTDEF" \
	COPTS="-D__unused= -fcommon" \
	all

##########################################################################
# 4. Package
##########################################################################
echo
echo "==> packaging"

# The image that is handed to the device: the same kernel without any
# symbol or debug information.
objcopy --strip-all "$OBJDIR/kernel.debug" "$OBJDIR/kernel.image"

if [ "$KERNCONF" = "PS4" ] && [ -f "$SRCTOP/../ps4-rootfs/md_root.img" ]; then
	echo "embedding md_root.img into kernel.image"
	python3 -c '
import sys
kpath, mpath = sys.argv[1], sys.argv[2]
with open(kpath, "r+b") as kf, open(mpath, "rb") as mf:
    k = kf.read()
    m = mf.read()
    s = k.find(b"MFS Filesystem goes here")
    e = k.find(b"MFS Filesystem had better STOP here")
    assert s >= 0 and e > s and len(m) <= (e - s), f"bad MFS slot: s={s} e={e} len={len(m)}"
    kf.seek(s)
    kf.write(m)
print(f"embedded {len(m)} bytes at offset {s} (slot {e - s} bytes)")
' "$OBJDIR/kernel.image" "$SRCTOP/../ps4-rootfs/md_root.img"
fi

ENTRY=$(readelf -h "$OBJDIR/kernel.image" | awk '/Entry point address/{print $4}')
KERNBASE=$(readelf -l "$OBJDIR/kernel.image" | awk '/LOAD/{print $3; exit}')

{
	echo "kernel:		$KERNCONF"
	echo "entry:		$ENTRY"
	echo "load_vaddr:	$KERNBASE"
	echo "image:		kernel.image"
	echo "image_size:	$(stat -c %s "$OBJDIR/kernel.image")"
	echo "image_sha256:	$(sha256sum "$OBJDIR/kernel.image" | awk '{print $1}')"
	echo "kernel_sha256:	$(sha256sum "$OBJDIR/kernel" | awk '{print $1}')"
	echo "debug_sha256:	$(sha256sum "$OBJDIR/kernel.debug" | awk '{print $1}')"
	echo "symbols_sha256:	$(sha256sum "$OBJDIR/kernel.symbols" | awk '{print $1}')"
} > "$OBJDIR/kernel.manifest"

echo
echo "==> kernel built:"
ls -l "$OBJDIR/kernel" "$OBJDIR/kernel.debug" "$OBJDIR/kernel.symbols" \
    "$OBJDIR/kernel.image" "$OBJDIR/kernel.manifest" 2>/dev/null || \
    ls -l "$OBJDIR"/kernel*
echo
cat "$OBJDIR/kernel.manifest"
