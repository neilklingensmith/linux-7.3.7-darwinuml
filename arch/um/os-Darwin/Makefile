# SPDX-License-Identifier: GPL-2.0
#
# UML host layer for macOS.  Everything listed in USER_OBJS is host code: it
# is compiled against the macOS SDK into the Mach-O host program (see
# arch/um/os-Darwin/host/Makefile), not into vmlinux.  kshim.o is the small
# kernel-side part of the interface.

KCOV_INSTRUMENT                := n

obj-y = kshim.o hostsleep.o powerbtn.o powerbtn_user.o codemap.o elf_aux.o execvp.o file.o helper.o irq.o main.o mem.o \
	process.o registers.o sigio.o signal.o start_up.o time.o tty.o \
	umid.o util.o skas/
obj-$(CONFIG_UML_NET_VECTOR) += vector_user.o
obj-$(CONFIG_UML_VNC) += vnc_user.o
obj-$(CONFIG_UML_VIRTIO_GPU_3D) += virgl_user.o
obj-$(CONFIG_SMP) += smp.o

USER_OBJS := powerbtn_user.o elf_aux.o execvp.o file.o helper.o irq.o main.o mem.o \
	process.o registers.o sigio.o signal.o start_up.o time.o tty.o \
	umid.o util.o vector_user.o vnc_user.o virgl_user.o smp.o

include $(srctree)/arch/um/scripts/Makefile.rules
