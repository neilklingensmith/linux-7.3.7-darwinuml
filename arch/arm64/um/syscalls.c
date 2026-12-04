// SPDX-License-Identifier: GPL-2.0
#include <linux/sched.h>
#include <linux/syscalls.h>
#include <linux/mm.h>
#include <asm/ptrace.h>

/* tpidr_el0 lives in the register set; the host applies it on resume */
void arch_switch_to(struct task_struct *to)
{
}

int arch_set_tls(struct task_struct *t, unsigned long tls)
{
	t->thread.regs.regs.gp[HOST_TLS] = tls;
	return 0;
}

void clear_flushed_tls(struct task_struct *task)
{
}

SYSCALL_DEFINE6(mmap, unsigned long, addr, unsigned long, len,
		unsigned long, prot, unsigned long, flags,
		unsigned long, fd, unsigned long, off)
{
	if (offset_in_page(off) != 0)
		return -EINVAL;
	return ksys_mmap_pgoff(addr, len, prot, flags, fd, off >> PAGE_SHIFT);
}
