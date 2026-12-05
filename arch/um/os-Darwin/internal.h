/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_OS_LINUX_INTERNAL_H
#define __UM_OS_LINUX_INTERNAL_H

#include <mm_id.h>
#include <stub-data.h>
#include <signal.h>
#include <pthread.h>

/*
 * elf_aux.c
 */
void scan_elf_aux(char **envp);

/*
 * mem.c
 */
void check_tmpexec(void);

/*
 * The CPU this code runs on, read afresh at every use.  A UML task, with
 * the host code on its stack, moves to another CPU's thread whenever it
 * sleeps, but the compiler computes a __thread variable's address once per
 * function (on Darwin, a call to its TLV accessor) and keeps it: host data
 * of a CPU must be an array indexed by this, not __thread.  The number is
 * in a pthread TSD slot, read through tpidrro_el0 (as in libSystem's
 * os/tsd.h); threads that are no CPU read 0.
 */
extern unsigned long um_cpu_slot;

static inline int um_this_cpu(void)
{
	unsigned long tsd;

	if (!IS_ENABLED(CONFIG_SMP))
		return 0;
	__asm__ volatile("mrs %0, tpidrro_el0" : "=r" (tsd));
	return (int)(long)((void **)(tsd & ~7UL))[um_cpu_slot];
}

/*
 * signal.c
 */
struct um_cpu_signals {
	int enabled;
	unsigned int pending;	/* SIG*_MASK */
	unsigned int active;
} __attribute__((aligned(64)));
extern struct um_cpu_signals um_cpu_signals[CONFIG_NR_CPUS];
#define signals_enabled (um_cpu_signals[um_this_cpu()].enabled)
int timer_alarm_pending(void);
void os_note_cpu_thread(int cpu);
pthread_t os_cpu_thread(int cpu);
void os_timer_sent(int cpu);
void os_check_base_mask(int cpu, sigset_t *mask);

/*
 * time.c
 */
int os_timer_armed(int cpu);

/*
 * skas/process.c
 */
void wait_stub_done(int pid);
void wait_stub_done_seccomp(struct mm_id *mm_idp, int running, int wait_sigsys);

/*
 * smp.c
 */
#define IPI_SIGNAL	SIGUSR2	/* macOS has no realtime signals */
#if IS_ENABLED(CONFIG_SMP)
void os_run_ipis(void);
unsigned int os_ipi_pending(int cpu);
#else
static inline void os_run_ipis(void) { }
static inline unsigned int os_ipi_pending(int cpu) { return 0; }
#endif

#endif /* __UM_OS_LINUX_INTERNAL_H */
