/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SYS_SIGCONTEXT_ARM64_H
#define __SYS_SIGCONTEXT_ARM64_H

/*
 * Host (Darwin) signal context <-> uml_pt_regs.  mcontext_t is Darwin's
 * pointer-to-__darwin_mcontext64; only the host side includes this.
 */
#include <stub-data.h>

extern void get_regs_from_mc(struct uml_pt_regs *, mcontext_t *);
extern void get_mc_from_regs(struct uml_pt_regs *regs, mcontext_t *mc,
			     int single_stepping);

#define GET_FAULTINFO_FROM_MC(fi, mc)					\
	{								\
		(fi).addr = (*(mc))->__es.__far;			\
		(fi).error_code = ((*(mc))->__es.__esr & (1 << 6)) ? 2 : 0; \
		(fi).trap_no = 14;					\
	}

#endif
