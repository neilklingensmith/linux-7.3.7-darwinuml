// SPDX-License-Identifier: GPL-2.0
/*
 * Linux arm64 signal frames for UML userspace.  Layout follows
 * arch/arm64/kernel/signal.c: struct rt_sigframe { siginfo; ucontext },
 * an FPSIMD record in uc_mcontext.__reserved, then a frame record {fp, lr}.
 */
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/ptrace.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include <asm/ucontext.h>
#include <asm/sigcontext.h>
#include <asm/unistd.h>
#include <as-layout.h>
#include <frame_kern.h>
#include <registers.h>
#include <skas.h>
#include <sysdep/stub.h>

struct rt_sigframe {
	struct siginfo info;
	struct ucontext uc;
};

struct frame_record {
	u64 fp;
	u64 lr;
};

/* regs->regs.fp holds v0..v31 (512 bytes), then fpsr, fpcr */
#define UM_FP_VREGS(regs)	((void *)(regs)->regs.fp)
#define UM_FP_FPSR(regs)	(((u64 *)(regs)->regs.fp)[64])
#define UM_FP_FPCR(regs)	(((u64 *)(regs)->regs.fp)[65])

static int copy_sc_to_user(struct sigcontext __user *sc, struct pt_regs *regs)
{
	struct faultinfo *fi = &current->thread.arch.faultinfo;
	struct fpsimd_context __user *fpsimd = (void __user *)sc->__reserved;
	struct _aarch64_ctx __user *end = (void __user *)(fpsimd + 1);
	int err = 0, i;

	err |= __put_user(fi->addr, &sc->fault_address);
	for (i = 0; i < 31; i++)
		err |= __put_user(regs->regs.gp[HOST_X0 + i], &sc->regs[i]);
	err |= __put_user(regs->regs.gp[HOST_SP], &sc->sp);
	err |= __put_user(regs->regs.gp[HOST_PC], &sc->pc);
	err |= __put_user(regs->regs.gp[HOST_PSTATE], &sc->pstate);

	err |= __put_user(FPSIMD_MAGIC, &fpsimd->head.magic);
	err |= __put_user(sizeof(struct fpsimd_context), &fpsimd->head.size);
	err |= __put_user((u32)UM_FP_FPSR(regs), &fpsimd->fpsr);
	err |= __put_user((u32)UM_FP_FPCR(regs), &fpsimd->fpcr);
	err |= __copy_to_user(fpsimd->vregs, UM_FP_VREGS(regs), sizeof(fpsimd->vregs));

	err |= __put_user(0, &end->magic);
	err |= __put_user(0, &end->size);
	return err;
}

static int copy_sc_from_user(struct pt_regs *regs, struct sigcontext __user *sc)
{
	struct fpsimd_context __user *fpsimd = (void __user *)sc->__reserved;
	u32 magic, fpsr, fpcr;
	u64 pstate;
	int err = 0, i;

	/* Always make any pending restarted system calls return -EINTR */
	current->restart_block.fn = do_no_restart_syscall;

	for (i = 0; i < 31; i++)
		err |= __get_user(regs->regs.gp[HOST_X0 + i], &sc->regs[i]);
	err |= __get_user(regs->regs.gp[HOST_SP], &sc->sp);
	err |= __get_user(regs->regs.gp[HOST_PC], &sc->pc);
	err |= __get_user(pstate, &sc->pstate);
	/* userspace may only change the condition flags */
	regs->regs.gp[HOST_PSTATE] = pstate & 0xf0000000UL;

	err |= __get_user(magic, &fpsimd->head.magic);
	if (!err && magic == FPSIMD_MAGIC) {
		err |= __get_user(fpsr, &fpsimd->fpsr);
		err |= __get_user(fpcr, &fpsimd->fpcr);
		err |= __copy_from_user(UM_FP_VREGS(regs), fpsimd->vregs,
					sizeof(fpsimd->vregs));
		UM_FP_FPSR(regs) = fpsr;
		UM_FP_FPCR(regs) = fpcr;
	}
	return err;
}

int setup_signal_stack_si(unsigned long stack_top, struct ksignal *ksig,
			  struct pt_regs *regs, sigset_t *set)
{
	struct rt_sigframe __user *frame;
	struct frame_record __user *record;
	unsigned long sp;
	int err = 0, sig = ksig->sig;

	sp = round_down(stack_top - sizeof(*frame) - sizeof(*record), 16);
	frame = (struct rt_sigframe __user *)sp;
	record = (struct frame_record __user *)(sp + sizeof(*frame));

	if (!access_ok(frame, sizeof(*frame) + sizeof(*record)))
		return 1;

	if (ksig->ka.sa.sa_flags & SA_SIGINFO)
		err |= copy_siginfo_to_user(&frame->info, &ksig->info);

	err |= __put_user(0, &frame->uc.uc_flags);
	err |= __put_user(NULL, &frame->uc.uc_link);
	err |= __save_altstack(&frame->uc.uc_stack, PT_REGS_SP(regs));
	err |= copy_sc_to_user(&frame->uc.uc_mcontext, regs);
	err |= __copy_to_user(&frame->uc.uc_sigmask, set, sizeof(*set));
	err |= __put_user(regs->regs.gp[HOST_FP], &record->fp);
	err |= __put_user(regs->regs.gp[HOST_LR], &record->lr);
	if (err)
		return err;

	PT_REGS_X(regs, 0) = sig;
	PT_REGS_X(regs, 1) = (unsigned long)&frame->info;
	PT_REGS_X(regs, 2) = (unsigned long)&frame->uc;
	PT_REGS_SP(regs) = sp;
	regs->regs.gp[HOST_FP] = (unsigned long)record;
	/* No vDSO: without SA_RESTORER return through the stub page */
	if (ksig->ka.sa.sa_flags & SA_RESTORER)
		regs->regs.gp[HOST_LR] = (unsigned long)ksig->ka.sa.sa_restorer;
	else
		regs->regs.gp[HOST_LR] = STUB_SIGRETURN;
	PT_REGS_IP(regs) = (unsigned long)ksig->ka.sa.sa_handler;
	return 0;
}

/* why a sigreturn failed: the frame and what is mapped there */
static void sigreturn_report(const char *step, unsigned long sp,
			     unsigned long lr)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;

	if (!printk_ratelimit())
		return;
	mmap_read_lock(mm);
	vma = vma_lookup(mm, sp);
	pr_warn("%s[%d] (tgid %d) cpu %d: rt_sigreturn failed (%s): sp %lx lr %lx; vma %lx-%lx flags %lx\n",
		current->comm, task_pid_nr(current), task_tgid_nr(current),
		smp_processor_id(), step, sp, lr,
		vma ? vma->vm_start : 0, vma ? vma->vm_end : 0,
		vma ? vma->vm_flags : 0);
	mmap_read_unlock(mm);
}

SYSCALL_DEFINE0(rt_sigreturn)
{
	struct pt_regs *regs = &current->thread.regs;
	unsigned long sp = PT_REGS_SP(regs), lr = regs->regs.gp[HOST_LR];
	struct rt_sigframe __user *frame = (struct rt_sigframe __user *)sp;
	const char *step;
	sigset_t set;

	step = "frame out of range";
	if (!access_ok(frame, sizeof(*frame)))
		goto segfault;
	step = "reading the signal mask";
	if (copy_from_user(&set, &frame->uc.uc_sigmask, sizeof(set)))
		goto segfault;
	set_current_blocked(&set);

	step = "reading the registers";
	if (copy_sc_from_user(regs, &frame->uc.uc_mcontext))
		goto segfault;
	step = "restoring the alternate stack";
	if (restore_altstack(&frame->uc.uc_stack))
		goto segfault;

	/* Avoid ERESTART handling */
	PT_REGS_SYSCALL_NR(regs) = -1;
	return PT_REGS_SYSCALL_RET(regs);

segfault:
	sigreturn_report(step, sp, lr);
	force_sig(SIGSEGV);
	return 0;
}
