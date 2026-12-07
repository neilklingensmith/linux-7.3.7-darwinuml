/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_PTRACE_H
#define __UM_ARM64_PTRACE_H

#include <linux/compiler.h>
#include <asm/ptrace-generic.h>

enum {
	REGSET_GPR,
	REGSET_FPR,
	REGSET_TLS,
};

#define user_mode(r) UPT_IS_USER(&(r)->regs)

#define PT_REGS_X(r, n)		UPT_X(&(r)->regs, n)
#define PT_REGS_ORIG_X0(r)	UPT_ORIG_X0(&(r)->regs)
#define PT_REGS_SYSCALL_RET(r)	PT_REGS_X(r, 0)
/* the syscall number register for a restart: x8 */
#define PT_REGS_ORIG_SYSCALL(r)	PT_REGS_X(r, 8)
#define PT_REGS_SET_SYSCALL_RETURN(r, res) (PT_REGS_X(r, 0) = (res))
/* syscall_rollback(): x0 back to the first argument (arm64's rollback) */
#define PT_REGS_SYSCALL_ROLLBACK(r) (PT_REGS_X(r, 0) = PT_REGS_ORIG_X0(r))
#define PT_FIX_EXEC_STACK(sp) do ; while (0)

#define profile_pc(regs) PT_REGS_IP(regs)

/* The syscall instruction is 4 bytes; restart re-executes it with x0 restored */
#define UPT_RESTART_SYSCALL(r)	do { UPT_IP(r) -= 4; UPT_X(r, 0) = UPT_ORIG_X0(r); } while (0)

static inline long regs_return_value(struct pt_regs *regs)
{
	return PT_REGS_X(regs, 0);
}

#define user_stack_pointer(regs) PT_REGS_SP(regs)

extern void arch_switch_to(struct task_struct *to);

#endif
