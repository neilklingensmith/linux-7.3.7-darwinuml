/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __FAULTINFO_ARM64_H
#define __FAULTINFO_ARM64_H

/*
 * Filled from the Mach exception (user faults) or the host signal's
 * ucontext (kernel faults).  esr is the ARM exception syndrome as far as
 * the host reveals it; we only rely on the write bit and the trap kind.
 */
struct faultinfo {
	int error_code;		/* bit 1: write access, bit 2: instruction fetch */
	unsigned long addr;
	int trap_no;		/* 14 == page fault, as on x86 */
};

#define FAULT_WRITE(fi) ((fi).error_code & 2)
#define FAULT_ADDRESS(fi) ((fi).addr)

#define SEGV_IS_FIXABLE(fi)	((fi)->trap_no == 14)

#define PTRACE_FULL_FAULTINFO 0

#define ___backtrack_faulted(_faulted)					\
	asm volatile (							\
		"adr %0, __get_kernel_nofault_faulted_%=\n"		\
		"str %0, %1\n"						\
		"mov %w0, #0\n"						\
		"b _end_%=\n"						\
		"__get_kernel_nofault_faulted_%=:\n"			\
		"mov %w0, #1\n"						\
		"_end_%=:"						\
		: "=&r" (_faulted),					\
		  "=m" (current->thread.segv_continue) ::		\
	)

#endif
