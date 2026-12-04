/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ELF_ARM64_H
#define __UM_ELF_ARM64_H

#include <asm/user.h>
#include <skas.h>

#define CORE_DUMP_USE_REGSET

#define R_AARCH64_NONE		0
#define R_AARCH64_ABS64		257
#define R_AARCH64_GLOB_DAT	1025
#define R_AARCH64_JUMP_SLOT	1026
#define R_AARCH64_RELATIVE	1027

#define elf_check_arch(x)	((x)->e_machine == EM_AARCH64)

#define ELF_CLASS	ELFCLASS64
#define ELF_DATA	ELFDATA2LSB
#define ELF_ARCH	EM_AARCH64

#define ELF_PLAT_INIT(regs, load_addr) do {				\
	int __i;							\
	for (__i = 0; __i < 31; __i++)					\
		PT_REGS_X(regs, __i) = 0;				\
} while (0)

typedef unsigned long elf_greg_t;

/* struct user_pt_regs: x0-x30, sp, pc, pstate */
#define ELF_NGREG 34
typedef elf_greg_t elf_gregset_t[ELF_NGREG];

typedef struct user_fpsimd_state elf_fpregset_t;

#define ELF_CORE_COPY_REGS(pr_reg, _regs)				\
	memcpy(pr_reg, (_regs)->regs.gp, ELF_NGREG * sizeof(elf_greg_t));

struct task_struct;

#define ELF_EXEC_PAGESIZE	PAGE_SIZE

/* Darwin keeps the low 4GB unmapped (__PAGEZERO), so PIEs go well above it */
#define ELF_ET_DYN_BASE		(TASK_SIZE / 3 * 2)

extern long elf_aux_hwcap;
#define ELF_HWCAP (elf_aux_hwcap)

#define ELF_PLATFORM "aarch64"

#define SET_PERSONALITY(ex) do {} while (0)

#endif
