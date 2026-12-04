// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/utsname.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/panic.h>
#include <asm/current.h>
#include <asm/ptrace.h>

void show_regs(struct pt_regs *regs)
{
	unsigned long *gp = regs->regs.gp;
	int i;

	printk("\n");
	print_modules();
	printk(KERN_INFO "Pid: %d, comm: %.20s %s %s\n", task_pid_nr(current),
		current->comm, print_tainted(), init_utsname()->release);
	printk(KERN_INFO "pc : %016lx  sp : %016lx  pstate : %08lx\n",
	       gp[HOST_PC], gp[HOST_SP], gp[HOST_PSTATE]);
	for (i = 0; i < 31; i += 2)
		printk(KERN_INFO "x%-2d: %016lx  x%-2d: %016lx\n",
		       i, gp[i], i + 1, i + 1 < 31 ? gp[i + 1] : 0UL);
}
