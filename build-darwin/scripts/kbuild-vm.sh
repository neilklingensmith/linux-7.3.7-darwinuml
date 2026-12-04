#!/bin/bash
# rsync the tree to the VM and build the UML arm64 kernel; print a summary of errors
cd /Users/neil/linux-7.3.7 || exit 1
rsync -a --delete --exclude .git --exclude build-darwin ./ gentoovm:linux-7.3.7/ || exit 1
ssh gentoovm "cd ~/linux-7.3.7 && make ARCH=um SUBARCH=arm64 O=/tmp/umlb arm64_defconfig >/dev/null 2>&1; make -k -j8 ARCH=um SUBARCH=arm64 O=/tmp/umlb ${1:-vmlinux} > /tmp/umlb/build.log 2>&1; echo rc=\$?; grep -E ': (fatal )?error:|undefined reference|ld: ' /tmp/umlb/build.log | sed 's|/home/neil/linux-7.3.7/||' | sort | uniq -c | sort -rn | head -${2:-40}"
