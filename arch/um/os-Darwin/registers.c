// SPDX-License-Identifier: GPL-2.0
/*
 * Register state for UML on macOS/arm64: the initial registers of a new
 * process, and conversion between the host's signal context (a Darwin
 * __darwin_mcontext64) and uml_pt_regs.
 */
#include <string.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <sysdep/ptrace.h>
#include <sysdep/ptrace_user.h>
#include <sysdep/mcontext.h>
#include <registers.h>

/* v0-v31 (16 bytes each), then fpsr and fpcr */
#define UM_FP_WORDS	(32 * 2 + 2)
unsigned long host_fp_size = UM_FP_WORDS * sizeof(unsigned long);

void get_safe_registers(unsigned long *regs, unsigned long *fp_regs)
{
	memset(regs, 0, MAX_REG_NR * sizeof(unsigned long));
	if (fp_regs)
		memset(fp_regs, 0, host_fp_size);
}

void get_regs_from_mc(struct uml_pt_regs *regs, mcontext_t *mc)
{
	struct __darwin_arm_thread_state64 *ss = &(*mc)->__ss;
	int i;

	for (i = 0; i < 29; i++)
		regs->gp[HOST_X0 + i] = ss->__x[i];
	regs->gp[HOST_FP] = ss->__fp;
	regs->gp[HOST_LR] = ss->__lr;
	regs->gp[HOST_SP] = ss->__sp;
	regs->gp[HOST_PC] = ss->__pc;
	regs->gp[HOST_PSTATE] = ss->__cpsr;
}

void get_mc_from_regs(struct uml_pt_regs *regs, mcontext_t *mc,
		      int single_stepping)
{
	struct __darwin_arm_thread_state64 *ss = &(*mc)->__ss;
	int i;

	for (i = 0; i < 29; i++)
		ss->__x[i] = regs->gp[HOST_X0 + i];
	ss->__fp = regs->gp[HOST_FP];
	ss->__lr = regs->gp[HOST_LR];
	ss->__sp = regs->gp[HOST_SP];
	ss->__pc = regs->gp[HOST_PC];
}

void mc_set_rip(void *_mc, void *target)
{
	mcontext_t *mc = _mc;

	(*mc)->__ss.__pc = (unsigned long) target;
}
