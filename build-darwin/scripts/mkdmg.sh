#!/bin/bash
# Package the app and a Linux disk image as one disk image to hand out,
# build-darwin/Salvinio-Mac.dmg: opened, it shows the app, a link to
# /Applications, the Linux image and a short "Start Here" note.  Copying the
# Linux image out of it (Finder, cp) keeps it sparse on APFS: the copy takes
# the space of its data, not its full size.
#
#   mkdmg.sh [-z ulfo|ulmo] IMAGE
#
# IMAGE: a raw .img (sparse, as mkarch.sh writes it), its name kept in the
# DMG.  -z: the compression, ulmo (LZMA, smaller, the default) or ulfo
# (LZFSE, faster to make).  The app is build-darwin/NAME.app (mkapp.sh;
# NAME "Salvinio Mac" unless set).
set -euo pipefail
T=$(cd "$(dirname "$0")/../.." && pwd)
B=$T/build-darwin
NAME=${NAME:-Salvinio Mac}
APP=$B/$NAME.app
OUT=${OUT:-$B/${NAME// /-}.dmg}
Z=ULMO
while getopts z: o; do
	case $o in
	z) Z=$(echo "$OPTARG" | tr a-z A-Z) ;;
	*) echo "usage: mkdmg.sh [-z ulfo|ulmo] IMAGE" >&2; exit 2 ;;
	esac
done
shift $((OPTIND - 1))
IMG=${1:?usage: mkdmg.sh [-z ulfo|ulmo] IMAGE}
[ -d "$APP" ] || { echo "mkdmg: no $APP (run mkapp.sh)" >&2; exit 1; }
[ -f "$IMG" ] || { echo "mkdmg: no $IMG" >&2; exit 1; }

# a growing APFS image, filled here, then compressed: hdiutil's own
# -srcfolder sizes the volume by the files' data but copies them unsparse
# (as ditto does), which a sparse disk image overflows; cp keeps the holes
RW=$B/dmg.tmp.sparseimage
rm -f "$RW"
size=$(( $(stat -f %z "$IMG") / 1073741824 + 2 ))g
hdiutil create -quiet -size $size -type SPARSE -fs APFS -volname "$NAME" "$RW"
ST=$(hdiutil attach -nobrowse -noverify "$RW" 2>/dev/null | awk -F'\t' 'END {print $NF}')
[ -d "$ST" ] || { echo "mkdmg: cannot attach $RW" >&2; exit 1; }
trap 'hdiutil detach -quiet -force "$ST" 2>/dev/null; rm -f "$RW"' EXIT
ditto "$APP" "$ST/$NAME.app"
cp "$IMG" "$ST/"
ln -s /Applications "$ST/Applications"
img=$(basename "$IMG")
cat > "$ST/Start Here.txt" <<EOT
$NAME: Linux on your Mac
========================

1. Drag "$NAME" onto the Applications folder in this window.

2. Drag "$img" into your Documents folder (or anywhere you keep
   files). This file is your Linux computer's disk: everything you do in
   Linux is saved in it.

3. Open $NAME from your Applications folder. The first time, macOS says
   it cannot check the app for malicious software: click Done, then open
   System Settings > Privacy & Security, scroll down to Security and click
   "Open Anyway". You only do this once.

4. In $NAME, click "Add Image..." and choose $img from your
   Documents folder. Then click Start. After about a minute the Linux
   desktop opens in a window of its own.

5. Log in as user salvinio, password salvinio. To change the password,
   open the Console app in Linux and type: passwd

You can eject this disk image and delete the .dmg file afterwards.
More help: https://salvinio.com
EOT

du -sh "$ST/$img"
hdiutil detach -quiet "$ST"
trap 'rm -f "$RW"' EXIT
rm -f "$OUT"
hdiutil convert -quiet "$RW" -format "$Z" -o "$OUT"
ls -l "$OUT"
