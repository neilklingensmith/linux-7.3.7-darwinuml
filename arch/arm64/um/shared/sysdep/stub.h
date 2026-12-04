/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SYSDEP_STUB_H
#define __SYSDEP_STUB_H
/*
 * On Darwin the stub process runs no stub code of its own: the kernel
 * process drives it entirely through Mach (task/thread ports and exception
 * messages).  The stub code page only holds small trampolines, at fixed
 * offsets, that userspace may be pointed at:
 *   STUB_SIGRETURN: "mov x8, #__NR_rt_sigreturn; <syscall>" for signal
 *                   handlers installed without SA_RESTORER (there is no vDSO)
 */
#include <as-layout.h>

#define STUB_SIGRETURN_OFFSET	0
#define STUB_SIGRETURN		(STUB_CODE + STUB_SIGRETURN_OFFSET)

#endif
