/* SPDX-License-Identifier: GPL-2.0 */
/*
 * UML processes on macOS: shared between skas/process.c and skas/mem.c.
 */
#ifndef __UM_DARWIN_SKAS_H
#define __UM_DARWIN_SKAS_H

#include <stdint.h>
#include <pthread.h>
#include <mach/mach.h>

/* A stub host process: one per UML address space (mm) */
#define UM_STUB_KEEP 16

struct um_stub;

/*
 * A host thread of a stub: one per CPU that has run the process, used by
 * that CPU alone, so that threads of the process run on several CPUs at
 * once (UML threads are not tied to host threads: any of the process's
 * threads runs on the stub thread of the CPU it runs on).
 */
struct um_sthread {
	mach_port_t thread;
	mach_port_t port;	/* its exception port: receive + send right */
	mach_port_t reply;	/* send-once right: the thread waits on it */
	unsigned long tls;	/* tpidrro_el0 last given to the thread */
	/* where the thread raised the exception we last received */
	unsigned long long exc_pc;
	struct um_stub *stub;
	/* debugging: the CPU using it (+1), and what was done with it */
	int owner;
	unsigned int hpos;
	struct um_shist {
		unsigned char op, cpu;
		unsigned short pid;
		unsigned int seq;
		unsigned long long pc;
	} hist[32];
};

struct um_stub {
	int pid;
	mach_port_t task;
	struct um_sthread th[CONFIG_NR_CPUS];	/* by CPU */
	/*
	 * Threads running the TLS trampoline, which is executable only
	 * while some do (it holds a host svc); tls_lock: a host mutex.
	 */
	pthread_mutex_t tls_lock;
	int tls_users;
	int map_err;		/* first failed map(), reported at resume */
	unsigned long map_err_addr;
	/*
	 * Host regions left in an emptied stub: what macOS does not let a
	 * task remove (the dyld shared region and its guard) and malloc's
	 * reclaim ring, kept on purpose.  map() keeps UML processes off them,
	 * unmap() leaves them alone.
	 */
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

/* Add [start, end) to the stub's keep list (merging with a neighbour) */
static inline void um_stub_keep(struct um_stub *s, unsigned long start,
				unsigned long end)
{
	if (s->n_keep && s->keep[s->n_keep - 1].end >= start &&
	    s->keep[s->n_keep - 1].start <= end) {
		if (start < s->keep[s->n_keep - 1].start)
			s->keep[s->n_keep - 1].start = start;
		if (end > s->keep[s->n_keep - 1].end)
			s->keep[s->n_keep - 1].end = end;
	} else if (s->n_keep < UM_STUB_KEEP) {
		s->keep[s->n_keep].start = start;
		s->keep[s->n_keep].end = end;
		s->n_keep++;
	} else {
		/* out of slots: widen the last one (keeping more is safe) */
		if (end > s->keep[s->n_keep - 1].end)
			s->keep[s->n_keep - 1].end = end;
	}
}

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
