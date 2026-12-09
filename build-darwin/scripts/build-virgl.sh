#!/bin/bash
# Build the 3D renderer's libraries for the host program (CONFIG_UML_VIRTIO_GPU_3D):
# libepoxy and virglrenderer, static, for the Mac's OpenGL (no EGL or GLX:
# os-Darwin/virgl_user.c makes the CGL contexts).  Everything stays in
# build-darwin/tools (git-ignored): a Python venv with meson, ninja,
# pkgconf and PyYAML, the sources, the build trees, and prefix/, which
# arch/um/os-Darwin/host/Makefile links from.  virgl-patches/ holds
# fixes to virglrenderer for the Mac's GL 4.1.
set -e
P=$(cd "$(dirname "$0")" && pwd)/virgl-patches
cd "$(dirname "$0")/../tools" 2>/dev/null || { mkdir -p "$(dirname "$0")/../tools"; cd "$(dirname "$0")/../tools"; }
T=$PWD
EPOXY=1.5.10
EPOXY_SHA=a7ced37f4102b745ac86d6a70a9da399cc139ff168ba6b8002b4d8d43c900c15
VIRGL=1.3.0
VIRGL_SHA=065bc56e89e6f631f96101cd62eba0748e48eb888b434edc86e89d05395e76f3
TARGET="-target arm64-apple-macos26.4"

[ -x venv/bin/meson ] || {
	python3 -m venv venv
	venv/bin/pip install -q meson ninja pkgconf pyyaml
}
export PATH=$T/venv/bin:$PATH PKG_CONFIG_PATH=$T/prefix/lib/pkgconfig

mkdir -p src
cd src
fetch() {	# url file sha256
	[ -f "$2" ] || curl -fsSL -o "$2" "$1"
	echo "$3  $2" | shasum -a 256 -c -
	tar xzf "$2"
}
fetch https://github.com/anholt/libepoxy/archive/refs/tags/$EPOXY.tar.gz \
	libepoxy-$EPOXY.tar.gz $EPOXY_SHA
fetch https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/$VIRGL/virglrenderer-$VIRGL.tar.gz \
	virglrenderer-$VIRGL.tar.gz $VIRGL_SHA
# fixes for the Mac's GL 4.1 (the tarball is unpacked afresh each time)
for p in "$P"/*.patch; do patch -s -p1 -d virglrenderer-$VIRGL < "$p"; done

common=(--prefix="$T/prefix" --libdir=lib -Ddefault_library=static
	-Dbuildtype=release -Dc_args="$TARGET" -Dc_link_args="$TARGET")
rm -rf b-epoxy b-virgl
meson setup b-epoxy libepoxy-$EPOXY "${common[@]}" \
	-Dglx=no -Degl=no -Dx11=false -Dtests=false > b-epoxy.log
ninja -C b-epoxy install > b-epoxy-build.log || { tail -30 b-epoxy-build.log; exit 1; }
meson setup b-virgl virglrenderer-$VIRGL "${common[@]}" \
	'-Dplatforms=[]' -Dvenus=false -Dvideo=false -Dtests=false > b-virgl.log
ninja -C b-virgl install > b-virgl-build.log || { tail -30 b-virgl-build.log; exit 1; }

# One object for the host program: virglrenderer's public API and what it
# needs, with libepoxy; everything but virgl_* and epoxy_* made private, as
# their internals reuse names of the host layer's (os_read_file, ...).
cd "$T/prefix/lib"
api=$(grep -oE '\bvirgl_[a-z0-9_]+ *\(' ../include/virgl/virglrenderer.h | tr -d ' (' | sort -u)
have=$(nm -g -P libvirglrenderer.a 2>/dev/null | awk '$2 == "T" {print $1}' | sort -u)
need=()
for f in $api epoxy_glGetString; do
	grep -qx "_$f" <<<"$have" || [ $f = epoxy_glGetString ] && need+=(-u "_$f")
done
ld -r -arch arm64 -platform_version macos 26.4 26.4 -o virgl-host.o \
	"${need[@]}" libvirglrenderer.a libepoxy.a \
	-exported_symbol '_virgl_*' -exported_symbol '_epoxy_*'
ls -l "$T/prefix/lib/virgl-host.o"
