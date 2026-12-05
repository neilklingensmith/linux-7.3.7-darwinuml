/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2005 Jeff Dike (jdike@karaya.com)
 */

#ifndef __MM_ID_H
#define __MM_ID_H

#include <linux/compiler_types.h>

#define STUB_MAX_FDS 4

struct mm_id {
	int pid;
	unsigned long stack;
	int syscall_data_len;

	/* Only used with SECCOMP mode */
	int sock;
	int syscall_fd_num;
	int syscall_fd_map[STUB_MAX_FDS];

#ifdef CONFIG_UML_HOST_DARWIN
	/* the host's state for the stub process (os-Darwin/skas) */
	void *host;
	/*
	 * SMP TLB shootdown (um_tlb_flush_running() in kernel/tlb.c): for
	 * each CPU, whether it runs the process in its stub, as
	 * (run << 8) | (cpu + 1) (0: not), and a count of page table changes,
	 * which no CPU runs the process without having synced first.
	 */
	unsigned long running[CONFIG_NR_CPUS];
	unsigned int sync_req;
#endif
};

#ifdef CONFIG_UML_HOST_DARWIN
/* make CPU cpu, running the process in its stub, stop it (os-Darwin/skas) */
void os_stub_kick(struct mm_id *mm_id, int cpu);
#endif

struct mutex *__get_turnstile(struct mm_id *mm_id);
void enter_turnstile(struct mm_id *mm_id) __acquires(__get_turnstile(mm_id));
void exit_turnstile(struct mm_id *mm_id) __releases(__get_turnstile(mm_id));

void notify_mm_kill(int pid);

#endif
