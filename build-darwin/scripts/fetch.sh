#!/bin/bash
# pull kernel build products the macOS host build needs
cd /Users/neil/linux-7.3.7/build-darwin || exit 1
rsync -a gentoovm:/tmp/umlb/include/generated/ include/generated/
rsync -a gentoovm:/tmp/umlb/arch/um/include/generated/ arch/um/include/generated/
mkdir -p arch/um/kernel; scp -q gentoovm:/tmp/umlb/arch/um/kernel/config.c arch/um/kernel/
scp -q gentoovm:/tmp/umlb/vmlinux .
# the full .config of that build, kept in git (the tree itself must have
# none: kbuild refuses O= builds of a tree with a .config)
scp -q gentoovm:/tmp/umlb/.config kernel.config
ssh gentoovm 'cd /tmp/umlb && find . -name host-objs.list | xargs cat' | tr ' ' '\n' | sed 's|^/home/neil/linux-7.3.7/||' | grep . | sort -u > host-srcs.raw
while read f; do
  if [ -f "/Users/neil/linux-7.3.7/$f" ]; then echo "/Users/neil/linux-7.3.7/$f"; else echo "$PWD/$f"; fi
done < host-srcs.raw > host-srcs.txt
wc -l < host-srcs.txt
scp -q gentoovm:/tmp/umlb/arch/arm64/include/generated/uapi/asm/unistd_64.h /Users/neil/linux-7.3.7/arch/um/os-Darwin/host/include/asm/linux_unistd_64.h
