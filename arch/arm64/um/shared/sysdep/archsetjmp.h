/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _KLIBC_ARCHSETJMP_H
#define _KLIBC_ARCHSETJMP_H

/* callee-saved state of AAPCS64 (identical for the Darwin ABI) */
struct __jmp_buf {
	unsigned long __x19, __x20, __x21, __x22, __x23, __x24;
	unsigned long __x25, __x26, __x27, __x28;
	unsigned long __fp;
	unsigned long __lr;	/* resume address */
	unsigned long __sp;
	unsigned long __d8, __d9, __d10, __d11, __d12, __d13, __d14, __d15;
};

typedef struct __jmp_buf jmp_buf[1];

#define JB_IP __lr
#define JB_SP __sp

/* HOST_* register indices from <generated/user_constants.h> */
static inline unsigned long get_thread_reg(int reg, jmp_buf *buf)
{
	switch (reg) {
	case 32: return buf[0]->__lr;	/* HOST_PC */
	case 31: return buf[0]->__sp;	/* HOST_SP */
	case 29: return buf[0]->__fp;	/* HOST_FP */
	default: return 0;
	}
}

#endif
