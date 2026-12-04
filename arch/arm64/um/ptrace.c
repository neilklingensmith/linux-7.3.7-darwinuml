// SPDX-License-Identifier: GPL-2.0
/*
 * ptrace and regsets for UML arm64: NT_PRSTATUS (user_pt_regs),
 * NT_PRFPREG (user_fpsimd_state) and NT_ARM_TLS.
 */
#include <linux/sched.h>
#include <linux/elf.h>
#include <linux/regset.h>
#include <linux/ptrace.h>
#include <linux/uaccess.h>
#include <asm/ptrace.h>

#define NGPR 34		/* x0-x30, sp, pc, pstate */

unsigned long getreg(struct task_struct *child, int regno)
{
	if (regno < 0 || regno >= NGPR)
		return 0;
	return child->thread.regs.regs.gp[regno];
}

int putreg(struct task_struct *child, int regno, unsigned long value)
{
	if (regno < 0 || regno >= NGPR)
		return -EIO;
	if (regno == HOST_PSTATE)
		value &= 0xf0000000UL;
	child->thread.regs.regs.gp[regno] = value;
	return 0;
}

int poke_user(struct task_struct *child, long addr, long data)
{
	if ((addr & 7) || addr < 0 || addr >= NGPR * 8)
		return -EIO;
	return putreg(child, addr / 8, data);
}

int peek_user(struct task_struct *child, long addr, long data)
{
	unsigned long tmp;

	if ((addr & 7) || addr < 0 || addr >= NGPR * 8)
		return -EIO;
	tmp = getreg(child, addr / 8);
	return put_user(tmp, (unsigned long __user *) data);
}

long subarch_ptrace(struct task_struct *child, long request,
		    unsigned long addr, unsigned long data)
{
	return -EIO;
}

static int gpr_get(struct task_struct *target, const struct user_regset *regset,
		   struct membuf to)
{
	return membuf_write(&to, target->thread.regs.regs.gp, NGPR * 8);
}

static int gpr_set(struct task_struct *target, const struct user_regset *regset,
		   unsigned int pos, unsigned int count,
		   const void *kbuf, const void __user *ubuf)
{
	unsigned long regs[NGPR];
	int ret, i;

	memcpy(regs, target->thread.regs.regs.gp, sizeof(regs));
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, regs, 0, sizeof(regs));
	if (ret)
		return ret;
	for (i = 0; i < NGPR; i++)
		putreg(target, i, regs[i]);
	return 0;
}

static int fpr_get(struct task_struct *target, const struct user_regset *regset,
		   struct membuf to)
{
	u64 *fp = (u64 *)target->thread.regs.regs.fp;
	u32 ctl[4] = { (u32)fp[64], (u32)fp[65], 0, 0 };

	membuf_write(&to, fp, 512);
	return membuf_write(&to, ctl, sizeof(ctl));
}

static int fpr_set(struct task_struct *target, const struct user_regset *regset,
		   unsigned int pos, unsigned int count,
		   const void *kbuf, const void __user *ubuf)
{
	struct user_fpsimd_state st;
	u64 *fp = (u64 *)target->thread.regs.regs.fp;
	int ret;

	memcpy(st.vregs, fp, 512);
	st.fpsr = fp[64];
	st.fpcr = fp[65];
	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &st, 0, sizeof(st));
	if (ret)
		return ret;
	memcpy(fp, st.vregs, 512);
	fp[64] = st.fpsr;
	fp[65] = st.fpcr;
	return 0;
}

static int tls_get(struct task_struct *target, const struct user_regset *regset,
		   struct membuf to)
{
	return membuf_store(&to, target->thread.regs.regs.gp[HOST_TLS]);
}

static int tls_set(struct task_struct *target, const struct user_regset *regset,
		   unsigned int pos, unsigned int count,
		   const void *kbuf, const void __user *ubuf)
{
	unsigned long tls = target->thread.regs.regs.gp[HOST_TLS];
	int ret;

	ret = user_regset_copyin(&pos, &count, &kbuf, &ubuf, &tls, 0, sizeof(tls));
	if (!ret)
		target->thread.regs.regs.gp[HOST_TLS] = tls;
	return ret;
}

static struct user_regset uml_arm64_regsets[] = {
	[REGSET_GPR] = {
		USER_REGSET_NOTE_TYPE(PRSTATUS),
		.n = NGPR, .size = 8, .align = 8,
		.regset_get = gpr_get, .set = gpr_set,
	},
	[REGSET_FPR] = {
		USER_REGSET_NOTE_TYPE(PRFPREG),
		.n = sizeof(struct user_fpsimd_state) / sizeof(u32),
		.size = sizeof(u32), .align = sizeof(u32),
		.regset_get = fpr_get, .set = fpr_set,
	},
	[REGSET_TLS] = {
		USER_REGSET_NOTE_TYPE(ARM_TLS),
		.n = 1, .size = 8, .align = 8,
		.regset_get = tls_get, .set = tls_set,
	},
};

static const struct user_regset_view user_uml_arm64_view = {
	.name = "aarch64", .e_machine = EM_AARCH64,
	.regsets = uml_arm64_regsets, .n = ARRAY_SIZE(uml_arm64_regsets),
};

const struct user_regset_view *task_user_regset_view(struct task_struct *tsk)
{
	return &user_uml_arm64_view;
}
