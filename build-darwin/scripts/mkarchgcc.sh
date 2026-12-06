#!/bin/bash
# Build Arch Linux ARM's gcc package with gcc's own programs (gcc, g++,
# cpp, cc1, cc1plus, collect2, lto1, lto-wrapper, ...) linked as PIE, for
# arch.img: Arch links them non-PIE, and UML on macOS runs no non-PIE
# program (nothing maps below 4 GiB).  See archgcc-pkgbuild.py for what
# differs from Arch's package.  The rest of the toolchain (binutils, the
# libgcc/libstdc++/... runtime packages) is PIE already.
#
# Built on the Linux VM (gentoovm) in a rootless Arch chroot (as mkarch.sh),
# at nice 19, on disk in $W, removed afterwards.  The package lands in
# $OUT; in the guest:  sudo pacman -U gcc-*.pkg.tar.*
# and IgnorePkg = gcc in /etc/pacman.conf, so an upgrade does not bring
# back the repo's.
set -e
OUT=${OUT:-/Users/neil/linux-7.3.7/build-darwin/pkgs}
W=${W:-/tmp/archgcc}
JOBS=${JOBS:-6}
REF=50e0a93f2daf	# ALARM PKGBUILDs commit: core/gcc 16.1.1+r12+g301eb08fa2c5-1
TAR=ArchLinuxARM-aarch64-latest.tar.gz
URL=http://os.archlinuxarm.org/os
RAW=https://raw.githubusercontent.com/archlinuxarm/PKGBUILDs/$REF/core/gcc
D=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"
ssh gentoovm "set -e; mkdir -p $W/pkgb; cd $W
if [ ! -f root/.ready ] && [ ! -f $TAR ]; then curl -sSfL --retry 5 --retry-all-errors -O $URL/$TAR; curl -sSfL --retry 5 --retry-all-errors -O $URL/$TAR.md5; md5sum -c $TAR.md5; fi
cd pkgb; for f in PKGBUILD c89 c99; do curl -sSfL --retry 5 --retry-all-errors -o \$f.orig $RAW/\$f; done; mv c89.orig c89; mv c99.orig c99"
scp -q "$D/archgcc-pkgbuild.py" gentoovm:$W/pkgb/
ssh gentoovm "cd $W/pkgb && python3 archgcc-pkgbuild.py PKGBUILD.orig PKGBUILD && rm archgcc-pkgbuild.py"
ssh gentoovm "unshare --map-root-user --map-auto --mount --pid --fork bash -s" <<OUTER
set -e; cd $W
if [ ! -f root/.ready ]; then
	rm -rf root; mkdir root; bsdtar -xpf $TAR -C root; rm -f $TAR $TAR.md5
	fresh=1
fi
mount -t proc proc root/proc; mount --rbind /dev root/dev; mount -t tmpfs tmpfs root/tmp
rm -f root/etc/resolv.conf; cp -L /etc/resolv.conf root/etc/resolv.conf
run() { chroot root /usr/bin/env -i PATH=/usr/bin HOME=/root TERM=dumb LANG=C "\$@"; }
if [ -n "\$fresh" ]; then
	sed -i -e 's/^CheckSpace/#CheckSpace/' -e '/^\[options\]/a DisableSandbox' root/etc/pacman.conf
	run pacman-key --init >/dev/null 2>&1
	run pacman-key --populate archlinuxarm >/dev/null 2>&1
	run pacman -Rns --noconfirm linux-aarch64 linux-firmware >/dev/null
	run pacman -Syu --noconfirm --needed base-devel libisl libmpc python zstd > pacman.log 2>&1 || { tail -20 pacman.log; exit 1; }
	run pacman -Scc --noconfirm >/dev/null
	run useradd -m builder
	touch root/.ready
fi
rm -rf root/build; mkdir root/build; cp -a pkgb/. root/build/; run chown -R builder: /build
# makepkg as builder (it refuses root); makepkg.conf's flags, -j$JOBS
chroot root /usr/bin/setpriv --reuid=builder --regid=builder --init-groups \
	/usr/bin/env -i PATH=/usr/bin HOME=/home/builder TERM=dumb LANG=C MAKEFLAGS=-j$JOBS \
	nice -n 19 bash -c 'cd /build && makepkg --nocheck --nodeps --noconfirm' > makepkg.log 2>&1 \
	|| { tail -40 makepkg.log; exit 1; }
cp root/build/gcc-*.pkg.tar.* .
umount -l root/tmp root/dev root/proc
OUTER
ssh gentoovm "cd $W && ls -l gcc-*.pkg.tar.*"
scp -q "gentoovm:$W/gcc-*.pkg.tar.*" "$OUT/"
[ -n "$KEEP" ] || ssh gentoovm "unshare --map-root-user --map-auto rm -rf $W"
ls -l "$OUT"/gcc-*.pkg.tar.*
