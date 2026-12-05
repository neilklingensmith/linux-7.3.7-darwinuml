// SPDX-License-Identifier: GPL-2.0
/*
 * UML SMP on macOS: each virtual CPU is a host thread, as on Linux
 * (os-Linux/smp.c, by Tiwei Bie).  macOS has neither realtime signals nor
 * pthread_sigqueue(), so an IPI is a bit in the target CPU's pending word
 * and a SIGUSR2 to its thread (IPI_SIGNAL), which takes the whole word.
 * The signal is sent only when the word was empty: a non-empty word has
 * a signal on its way already, and its handler will see the new bit.
 *
 * Like SIGALRM, the IPI is soft-masked: while the CPU's interrupts are off
 * (signals_enabled == 0) the handler only marks it pending, and
 * unblock_signals() runs it.  So os_local_ipi_enable/disable have nothing
 * to do (the Linux version changes the signal mask on every irq toggle).
 */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <kern_util.h>
#include <um_malloc.h>
#include <init.h>
#include <os.h>
#include <smp.h>
#include "internal.h"

struct cpu_thread_data {
	int cpu;
	sigset_t sigset;
};

int uml_curr_cpu(void)
{
	return um_this_cpu();
}

static unsigned int ipi_pending[CONFIG_NR_CPUS];

static void *cpu_thread(void *arg)
{
	struct cpu_thread_data *data = arg;

	os_note_cpu_thread(data->cpu);

	uml_start_secondary(data);

	return NULL;
}

int os_start_cpu_thread(int cpu)
{
	struct cpu_thread_data *data;
	sigset_t sigset, oset;
	pthread_t t;
	int err;

	data = uml_kmalloc(sizeof(*data), UM_GFP_ATOMIC);
	if (!data)
		return -ENOMEM;

	/* the thread starts with everything blocked: os_start_secondary() */
	sigfillset(&sigset);
	if (pthread_sigmask(SIG_SETMASK, &sigset, &oset)) {
		err = ENOMEM;
		goto err;
	}

	data->cpu = cpu;
	data->sigset = oset;

	err = pthread_create(&t, NULL, cpu_thread, data);
	pthread_sigmask(SIG_SETMASK, &oset, NULL);
	if (err != 0)
		goto err;
	pthread_detach(t);

	return 0;

err:
	kfree(data);
	return -um_darwin_to_linux_errno(err);
}

void os_start_secondary(void *arg, jmp_buf *switch_buf)
{
	struct cpu_thread_data *data = arg;

	/*
	 * Device interrupts (SIGIO, SIGWINCH, SIGCHLD) and the power
	 * management wakeup stay with CPU 0, as on Linux: block them here.
	 * The timer (SIGALRM) and IPIs are this CPU's own, soft-masked by
	 * signals_enabled, which is 0 until the CPU enables interrupts.
	 */
	sigaddset(&data->sigset, SIGIO);
	sigaddset(&data->sigset, SIGWINCH);
	sigaddset(&data->sigset, SIGCHLD);
	sigaddset(&data->sigset, SIGUSR1);
	sigdelset(&data->sigset, SIGALRM);
	sigdelset(&data->sigset, IPI_SIGNAL);

	if (pthread_sigmask(SIG_SETMASK, &data->sigset, NULL))
		panic("Failed to set the signal mask of CPU %d", data->cpu);

	kfree(data);
	longjmp(*switch_buf, 1);

	/* unreachable */
	printk(UM_KERN_ERR "impossible long jump!");
	fatal_sigsegv();
}

int os_send_ipi(int cpu, int vector)
{
	pthread_t t = os_cpu_thread(cpu);

	if (__atomic_fetch_or(&ipi_pending[cpu], 1u << vector,
			      __ATOMIC_SEQ_CST))
		return 0;
	return -um_darwin_to_linux_errno(pthread_kill(t, IPI_SIGNAL));
}

/* for the watchdog (signal.c) */
unsigned int os_ipi_pending(int cpu)
{
	return __atomic_load_n(&ipi_pending[cpu], __ATOMIC_SEQ_CST);
}

/* Run this CPU's pending IPIs; interrupts are off (signals_enabled 0) */
void os_run_ipis(void)
{
	unsigned int pending;

	while ((pending = __atomic_exchange_n(&ipi_pending[um_this_cpu()], 0,
					      __ATOMIC_SEQ_CST))) {
		while (pending) {
			int vector = __builtin_ctz(pending);

			pending &= pending - 1;
			uml_ipi_handler(vector);
		}
	}
}

void os_local_ipi_enable(void)
{
}

void os_local_ipi_disable(void)
{
}

void __init os_init_smp(void)
{
	set_handler(IPI_SIGNAL);
}
