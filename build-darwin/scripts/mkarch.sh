#!/bin/bash
# Build build-darwin/arch.img: Arch Linux ARM (aarch64) with GNOME, for
# scripts/run-gnome.sh (IMG=arch.img VNC=5901): systemd, GDM's login
# screen on the UML display, sshd.  The settings are arch-files.sh's.
#
# Runs in the Linux VM (aarch64): the Arch Linux ARM rootfs, its own pacman
# in a chroot, in a user namespace that maps root to us and the other users
# to our subordinate ids, so mke2fs records the right owners without real
# root.
set -e
SIZE=${SIZE:-20G}
OUT=${OUT:-/Users/neil/linux-7.3.7/build-darwin/arch.img}
W=${W:-/tmp/arch}		# the VM's work directory
TAR=ArchLinuxARM-aarch64-latest.tar.gz
URL=http://os.archlinuxarm.org/os
PKGS="gdm gnome-shell gnome-session gnome-settings-daemon gnome-control-center
  gnome-console nautilus gnome-text-editor gnome-keyring xdg-user-dirs-gtk
  mesa xorg-xwayland pipewire pipewire-pulse wireplumber adwaita-icon-theme
  cantarell-fonts ttf-dejavu noto-fonts openssh sudo vim less base-devel git"
# mesa: llvmpipe (software rendering) and GBM for mutter on the display
D=$(cd "$(dirname "$0")" && pwd)

ssh gentoovm "mkdir -p $W; cd $W;
  [ -f $TAR ] || { curl -sSfL --retry 3 -O $URL/$TAR &&
    curl -sSfL -O $URL/$TAR.md5 && md5sum -c $TAR.md5; }"
scp -q "$D/arch-files.sh" gentoovm:$W/arch-files.sh
ssh gentoovm "unshare --map-root-user --map-auto --mount --pid --fork bash -s" <<OUTER
set -e; cd $W
R=$W/root
rm -rf root; mkdir root; bsdtar -xpf $TAR -C root
mount -t proc proc root/proc
mount --rbind /dev root/dev
mount -t tmpfs tmpfs root/tmp
rm -f root/etc/resolv.conf; cp -L /etc/resolv.conf root/etc/resolv.conf
# pacman in a chroot of a user namespace: no download sandbox (it would
# switch to the alpm user), no disk space check (no mount table)
sed -i -e 's/^CheckSpace/#CheckSpace/' -e '/^\[options\]/a DisableSandbox' root/etc/pacman.conf
run() { chroot root /usr/bin/env -i PATH=/usr/bin HOME=/root TERM=dumb LANG=C "\$@"; }
run pacman-key --init >/dev/null 2>&1
run pacman-key --populate archlinuxarm >/dev/null 2>&1
# UML is the kernel: not the rootfs's own, nor its firmware
run pacman -Rns --noconfirm linux-aarch64 linux-firmware >/dev/null
# (the hooks that need a running systemd, or real root's /dev, fail here:
# harmless)
run pacman -Syu --noconfirm --needed $(echo $PKGS) > pacman.log 2>&1 ||
	{ tail -20 pacman.log; exit 1; }
run pacman -Scc --noconfirm >/dev/null
sed -i -e 's/^#CheckSpace/CheckSpace/' -e '/^DisableSandbox$/d' root/etc/pacman.conf
ROOT=root bash arch-files.sh
umount -l root/tmp root/dev root/proc
du -sh root 2>/dev/null || true
rm -f arch.img; truncate -s $SIZE arch.img
mkfs.ext4 -q -F -L arch -d root arch.img
rm -rf root
ls -ls arch.img
OUTER
# compressed over ssh, written sparse (the image is mostly unused space)
ssh gentoovm "gzip -1 -c $W/arch.img" | gunzip -c |
	dd of="$OUT" bs=1m conv=sparse status=none
ssh gentoovm "rm -f $W/arch.img"
ls -ls "$OUT"
