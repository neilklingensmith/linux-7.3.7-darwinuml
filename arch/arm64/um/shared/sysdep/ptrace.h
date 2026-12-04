/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SYSDEP_ARM64_PTRACE_H
#define __SYSDEP_ARM64_PTRACE_H

#include <generated/user_constants.h>
#include <sysdep/faultinfo.h>

#define MAX_REG_OFFSET (UM_FRAME_SIZE)
#define MAX_REG_NR ((MAX_REG_OFFSET) / sizeof(unsigned long))

#define REGS_IP(r) ((r)[HOST_PC])
#define REGS_SP(r) ((r)[HOST_SP])
#define REGS_X(r, n) ((r)[HOST_X0 + (n)])

#define UPT_IP(r) REGS_IP((r)->gp)
#define UPT_SP(r) REGS_SP((r)->gp)
#define UPT_X(r, n) REGS_X((r)->gp, n)
#define UPT_FP(r) ((r)->gp[HOST_FP])
#define UPT_LR(r) ((r)->gp[HOST_LR])
#define UPT_PSTATE(r) ((r)->gp[HOST_PSTATE])
#define UPT_ORIG_X0(r) ((r)->gp[HOST_ORIG_X0])
#define UPT_TLS(r) ((r)->gp[HOST_TLS])

#define UPT_SYSCALL_ARG1(r) UPT_ORIG_X0(r)
#define UPT_SYSCALL_ARG2(r) UPT_X(r, 1)
#define UPT_SYSCALL_ARG3(r) UPT_X(r, 2)
#define UPT_SYSCALL_ARG4(r) UPT_X(r, 3)
#define UPT_SYSCALL_ARG5(r) UPT_X(r, 4)
#define UPT_SYSCALL_ARG6(r) UPT_X(r, 5)

extern unsigned long host_fp_size;

struct uml_pt_regs {
	unsigned long gp[MAX_REG_NR];
	struct faultinfo faultinfo;
	long syscall;
	int is_user;

	/* FP/SIMD state: v0-v31, fpsr, fpcr */
	unsigned long fp[];
};

#define EMPTY_UML_PT_REGS { }

#define UPT_SYSCALL_NR(r) ((r)->syscall)
#define UPT_FAULTINFO(r) (&(r)->faultinfo)
#define UPT_IS_USER(r) ((r)->is_user)

extern int arch_init_registers(int pid);

#endif
