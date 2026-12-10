#!/bin/bash
# Build build-darwin/NAME.app (and NAME.zip with spaces as dashes, to hand
# out; NAME: "Salvinio Mac" unless set): the launcher
# (arch/um/os-Darwin/app, Swift) with the UML host program (linux, vmlinux
# inside) and gvproxy in Contents/Helpers.  Disk images stay outside.
# Signed ad hoc: on another Mac, the first open needs System Settings >
# Privacy & Security > Open Anyway.
set -euo pipefail
T=$(cd "$(dirname "$0")/../.." && pwd)
B=$T/build-darwin
SRC=$T/arch/um/os-Darwin/app
NAME=${NAME:-Salvinio Mac}
APP=$B/$NAME.app
ZIP=$B/${NAME// /-}.zip
for f in "$B/linux" "$B/gvproxy"; do
	[ -x "$f" ] || { echo "mkapp: no $f" >&2; exit 1; }
done

TMP=$APP.tmp
rm -rf "$TMP"
mkdir -p "$TMP/Contents/MacOS" "$TMP/Contents/Helpers" "$TMP/Contents/Resources"

swiftc -O -swift-version 5 -parse-as-library -target arm64-apple-macos14.0 \
	-o "$TMP/Contents/MacOS/$NAME" "$SRC"/*.swift

version=$(git -C "$T" describe --tags --always --dirty 2>/dev/null || echo 0)
build=$(git -C "$T" rev-list --count HEAD 2>/dev/null || echo 1)
source=$(git -C "$T" remote get-url origin 2>/dev/null | sed 's|git@github.com:|https://github.com/|; s|\.git$||')
sed -e "s|@NAME@|$NAME|g" -e "s|@VERSION@|${version#v}|" -e "s|@BUILD@|$build|" -e "s|@SOURCE@|$source|" \
	"$SRC/Info.plist" > "$TMP/Contents/Info.plist"
printf 'APPL????' > "$TMP/Contents/PkgInfo"

# the icon, drawn by mkicon.swift at every size
swiftc -O -o "$B/mkicon" "$SRC/icon/mkicon.swift"
rm -rf "$B/AppIcon.iconset"
"$B/mkicon" "$B/AppIcon.iconset"
iconutil -c icns "$B/AppIcon.iconset" -o "$TMP/Contents/Resources/AppIcon.icns"
rm -rf "$B/AppIcon.iconset" "$B/mkicon"

cp "$B/linux" "$B/gvproxy" "$TMP/Contents/Helpers/"
cp "$T/COPYING" "$TMP/Contents/Resources/COPYING-linux.txt"
cat > "$TMP/Contents/Resources/NOTICE.txt" <<EOT
$NAME: User Mode Linux for macOS (arm64).

Contents/Helpers/linux is Linux $(sed -n 's/^VERSION = //p' "$T/Makefile").$(sed -n 's/^PATCHLEVEL = //p' "$T/Makefile").$(sed -n 's/^SUBLEVEL = //p' "$T/Makefile") built as User Mode Linux,
licensed under the GNU GPL version 2 (COPYING-linux.txt).  Its source,
and the launcher's: $source (commit $(git -C "$T" rev-parse --short HEAD)).

Contents/Helpers/gvproxy is gvisor-tap-vsock's gvproxy, licensed under the
Apache License 2.0: https://github.com/containers/gvisor-tap-vsock
EOT
# 3D (CONFIG_UML_VIRTIO_GPU_3D) links virglrenderer and libepoxy into linux
V=$B/tools/src
if grep -q virgl_renderer_init "$B/linux"; then
	for p in "virglrenderer virglrenderer-1.3.0" "libepoxy libepoxy-1.5.10"; do
		set -- $p
		[ -f "$V/$2/COPYING" ] || { echo "mkapp: no $V/$2/COPYING" >&2; exit 1; }
		cp "$V/$2/COPYING" "$TMP/Contents/Resources/COPYING-$1.txt"
	done
	cat >> "$TMP/Contents/Resources/NOTICE.txt" <<EOT

Contents/Helpers/linux also contains virglrenderer 1.3.0 (patched as in
build-darwin/scripts/virgl-patches) and libepoxy 1.5.10, built by
build-darwin/scripts/build-virgl.sh; both under the MIT license
(COPYING-virglrenderer.txt, COPYING-libepoxy.txt).
EOT
fi

# inside out: helpers (linux with its entitlement), then the app
codesign -s - -f --entitlements "$T/arch/um/os-Darwin/host/linux.entitlements" \
	"$TMP/Contents/Helpers/linux"
codesign -s - -f "$TMP/Contents/Helpers/gvproxy"
codesign -s - -f "$TMP"
codesign --verify --strict "$TMP"

rm -rf "$APP"
mv "$TMP" "$APP"
rm -f "$ZIP"
ditto -c -k --sequesterRsrc --keepParent "$APP" "$ZIP"
echo "mkapp: $APP ($(du -sh "$APP" | cut -f1)), $ZIP ($(du -h "$ZIP" | cut -f1))"
