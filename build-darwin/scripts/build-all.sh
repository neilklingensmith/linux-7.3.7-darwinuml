#!/bin/bash
# Kernel (ELF, in the Linux VM) -> fetch products -> host program (Mach-O, here)
set -e
D=$(cd "$(dirname "$0")" && pwd)
"$D/kbuild-vm.sh"
"$D/fetch.sh"
cd /Users/neil/linux-7.3.7
make -f arch/um/os-Darwin/host/Makefile KOBJ=build-darwin -j8
