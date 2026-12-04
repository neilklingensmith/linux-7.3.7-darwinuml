#!/bin/bash
# Build build-darwin/alpine.img: an ext4 image of the Alpine aarch64
# minirootfs, with an inittab for UML (busybox init, shell on the console).
# Runs the work in the Linux VM, inside a user namespace (unshare -r) so the
# files mke2fs copies in are owned by root without root privileges.
# The network device vec0, if there is one, is configured by DHCP.
# EXTRA="path ..." copies those files (paths in the VM) to /usr/local/bin.
set -e
VER=${VER:-3.24.4}
SIZE=${SIZE:-4096M}
TAR=alpine-minirootfs-$VER-aarch64.tar.gz
ssh gentoovm "unshare -r bash -s" <<OUTER
set -e; mkdir -p /tmp/alpine; cd /tmp/alpine
  if [ ! -f $TAR ]; then
    curl -sfO https://dl-cdn.alpinelinux.org/alpine/v${VER%.*}/releases/aarch64/$TAR
    curl -sfO https://dl-cdn.alpinelinux.org/alpine/v${VER%.*}/releases/aarch64/$TAR.sha256
    sha256sum -c $TAR.sha256
  fi
  rm -rf root; mkdir root; tar -C root --no-same-owner -xzf $TAR
  mv root/etc/inittab root/etc/inittab.alpine
  cat > root/etc/inittab <<'EOF'
# UML test inittab (Alpine's original: /etc/inittab.alpine).  The shell runs
# on tty0, the UML console, not on /dev/console: Linux never makes
# /dev/console a controlling terminal, so a shell there has no job control.
::sysinit:/bin/mount -t proc proc /proc
::sysinit:/bin/mount -t sysfs sysfs /sys
::sysinit:/bin/mount -o remount,rw /
::sysinit:/bin/mount -t tmpfs -o nosuid,nodev,mode=0755 tmpfs /run
::sysinit:/bin/hostname uml
::sysinit:/sbin/ifup lo
::sysinit:/bin/sh -c '[ ! -e /sys/class/net/vec0 ] || /sbin/ifup vec0'
::sysinit:/bin/echo "busybox init: sysinit done"
tty0::respawn:/sbin/getty 38400 tty0 linux
::shutdown:/bin/umount -a -r
EOF
  echo 'uml' > root/etc/hostname
  # vec0, the vector network device (vec0:transport=unixgram,... on the
  # command line), is configured by DHCP from gvproxy (scripts/run-net.sh)
  cat > root/etc/network/interfaces <<'EOF'
auto lo
iface lo inet loopback

iface vec0 inet dhcp
EOF
  for f in $EXTRA; do cp \$f root/usr/local/bin/; done
  rm -f alpine.img; truncate -s $SIZE alpine.img
  mkfs.ext4 -q -F -L alpine -d root alpine.img
  ls -l alpine.img
OUTER
scp -q gentoovm:/tmp/alpine/alpine.img /Users/neil/linux-7.3.7/build-darwin/alpine.img
ls -l /Users/neil/linux-7.3.7/build-darwin/alpine.img
