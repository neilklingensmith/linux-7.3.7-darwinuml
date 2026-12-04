# SPDX-License-Identifier: GPL-2.0
#
# UML arm64 subarch (kernel side).  The host side lives in arch/um/os-Darwin.

obj-y = delay.o fault.o mem.o ptrace.o setjmp.o signal.o syscalls.o sysrq.o \
	sys_call_table.o

include/generated/user_constants.h: $(src)/user_constants.h FORCE
	$(call filechk,copy_constants)

filechk_copy_constants = cat $<

include $(srctree)/arch/um/scripts/Makefile.rules
