#!/bin/bash
# Build build-darwin/gnome.img: Alpine aarch64 with a headless GNOME session
# served over RDP (gnome-remote-desktop), for scripts/run-gnome.sh.
#
# Runs in the Linux VM: Alpine's own apk installs the packages into the
# minirootfs inside a chroot, in a user namespace that maps root to us and
# the other users and groups (messagebus, polkitd, ...) to our subordinate
# ids, so mke2fs records the right owners without real root.
set -e
VER=${VER:-3.24.4}
SIZE=${SIZE:-8G}
OUT=${OUT:-/Users/neil/linux-7.3.7/build-darwin/gnome.img}
TAR=alpine-minirootfs-$VER-aarch64.tar.gz
PKGS="dbus dbus-x11 gnome-shell gnome-session gnome-settings-daemon
  gnome-remote-desktop gnome-console pipewire wireplumber mesa-dri-gallium
  adwaita-icon-theme font-cantarell font-dejavu openssl
  gdm polkit-common fuse3 openssh-server"
# gdm and polkit-common: gnome-shell needs their typelibs (gdm is not run);
# fuse3: gnome-remote-desktop's clipboard is a FUSE mount (fusermount3);
# openssh-server: ssh in (run-gnome.sh forwards the Mac's port 2222 to it)
D=$(cd "$(dirname "$0")" && pwd)

ssh gentoovm "mkdir -p /tmp/gnome; cd /tmp/gnome;
  [ -f $TAR ] || { curl -sfO https://dl-cdn.alpinelinux.org/alpine/v${VER%.*}/releases/aarch64/$TAR &&
    curl -sfO https://dl-cdn.alpinelinux.org/alpine/v${VER%.*}/releases/aarch64/$TAR.sha256 &&
    sha256sum -c $TAR.sha256; }"
scp -q "$D/gnome-files.sh" gentoovm:/tmp/gnome/gnome-files.sh
ssh gentoovm "unshare --map-root-user --map-auto --mount --pid --fork bash -s" <<OUTER
set -e; cd /tmp/gnome
rm -rf root; mkdir root; tar -C root -xzf $TAR
cp /etc/resolv.conf root/etc/resolv.conf
mount -t proc proc root/proc
mount --rbind /dev root/dev
chroot root /sbin/apk update -q
# Alpine's PATH: package scripts run adduser and the like from /usr/sbin
chroot root /usr/bin/env PATH=/usr/sbin:/usr/bin:/sbin:/bin \
	/sbin/apk add -q $(echo $PKGS)
# the UML setup: init, users, the GNOME/RDP session (gnome-files.sh)
ROOT=root bash gnome-files.sh
umount -l root/dev root/proc
rm -f root/etc/resolv.conf
du -sh root
rm -f gnome.img; truncate -s $SIZE gnome.img
mkfs.ext4 -q -F -L gnome -d root gnome.img
rm -rf root
ls -ls gnome.img
OUTER
# compressed over ssh, written sparse (the image is mostly unused space)
ssh gentoovm "gzip -1 -c /tmp/gnome/gnome.img" | gunzip -c |
	dd of="$OUT" bs=1m conv=sparse status=none
ssh gentoovm 'rm -f /tmp/gnome/gnome.img'
ls -ls "$OUT"
