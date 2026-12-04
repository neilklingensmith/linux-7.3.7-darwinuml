/* SPDX-License-Identifier: GPL-2.0 */
/*
 * UML processes on macOS: shared between skas/process.c and skas/mem.c.
 */
#ifndef __UM_DARWIN_SKAS_H
#define __UM_DARWIN_SKAS_H

#include <stdint.h>
#include <mach/mach.h>

/* A stub host process: one per UML address space (mm) */
#define UM_STUB_KEEP 2

struct um_stub {
	int pid;
	mach_port_t task, thread;
	mach_port_t port;	/* its exception port: receive + send right */
	mach_port_t reply;	/* send-once right: the stub waits on it */
	unsigned long tls;	/* tpidrro_el0 last given to the stub */
	int map_err;		/* first failed map(), reported at resume */
	unsigned long map_err_addr;
	/* host regions that must survive in the stub (malloc's reclaim ring) */
	struct { unsigned long start, end; } keep[UM_STUB_KEEP];
	int n_keep;
	struct um_stub *next;
};

/*
 * Instruction rewriting.  XNU does not let a process keep tpidr_el0 (it
 * is clobbered on context switch), so Linux's TLS register becomes the
 * read-only tpidrro_el0, set by the kernel through a trampoline.
 */
#define UM_BRK(imm)		(0xd4200000u | ((uint32_t)(imm) << 5))
#define UM_SVC_MASK		0xffe0001fu	/* svc #imm, any imm */
#define UM_SVC_BITS		0xd4000001u
#define UM_MRS_TPIDR		0xd53bd040u	/* mrs xN, tpidr_el0 */
#define UM_MRS_TPIDRRO		0xd53bd060u	/* mrs xN, tpidrro_el0 */
#define UM_MSR_TPIDR		0xd51bd040u	/* msr tpidr_el0, xN */

#define UM_BRK_SYSCALL		0x5a5		/* was svc */
#define UM_BRK_TLS_DONE		0x5a6		/* end of the TLS trampoline */
#define UM_BRK_FORKED		0x5a7		/* a new stub's first trap */
#define UM_BRK_PARK		0x5a9		/* stub parked by the kernel */
#define UM_BRK_SET_TLS		0x600		/* | N: was msr tpidr_el0, xN */

unsigned long um_patch_code(uint32_t *insn, unsigned long n);

/* Does [addr, addr + len) touch a region the stub must keep? */
static inline int um_stub_kept(struct um_stub *s, unsigned long addr,
			       unsigned long len)
{
	int i;

	for (i = 0; i < s->n_keep; i++)
		if (addr < s->keep[i].end && addr + len > s->keep[i].start)
			return 1;
	return 0;
}

#endif
