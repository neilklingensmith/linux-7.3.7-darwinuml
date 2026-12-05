// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2015 Anton Ivanov (aivanov@{brocade.com,kot-begemot.co.uk})
 * Copyright (C) 2015 Thomas Meyer (thomas@m3y3r.de)
 * Copyright (C) 2004 PathScale, Inc
 * Copyright (C) 2004 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <stdlib.h>
#include <stdarg.h>
#include <stdbool.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/time.h>
#include <unistd.h>
#include <as-layout.h>
#include <kern_util.h>
#include <os.h>
#include <skas.h>
#include <smp.h>
#include <sysdep/mcontext.h>
#include <um_malloc.h>
#include <sys/ucontext.h>
#include <timetravel.h>
#include "internal.h"

void (*sig_info[NSIG])(int, struct siginfo *, struct uml_pt_regs *, void *mc) = {
	[SIGTRAP]	= relay_signal,
	[SIGFPE]	= relay_signal,
	[SIGILL]	= relay_signal,
	[SIGWINCH]	= winch,
	[SIGBUS]	= relay_signal,
	[SIGSEGV]	= segv_handler,
	[SIGIO]		= sigio_handler,
	[SIGCHLD]	= sigchld_handler,
};

/* Darwin signal number -> Linux signal number, for the kernel's handlers */
static const unsigned char linux_signo[NSIG] = {
	[SIGHUP] = 1, [SIGINT] = 2, [SIGQUIT] = 3, [SIGILL] = 4,
	[SIGTRAP] = 5, [SIGABRT] = 6, [SIGEMT] = 7, [SIGFPE] = 8,
	[SIGKILL] = 9, [SIGBUS] = 7, [SIGSEGV] = 11, [SIGSYS] = 31,
	[SIGPIPE] = 13, [SIGALRM] = 14, [SIGTERM] = 15, [SIGURG] = 23,
	[SIGSTOP] = 19, [SIGTSTP] = 20, [SIGCONT] = 18, [SIGCHLD] = 17,
	[SIGTTIN] = 21, [SIGTTOU] = 22, [SIGIO] = 29, [SIGXCPU] = 24,
	[SIGXFSZ] = 25, [SIGVTALRM] = 26, [SIGPROF] = 27, [SIGWINCH] = 28,
	[SIGINFO] = 30, [SIGUSR1] = 10, [SIGUSR2] = 12,
};

static void sig_handler_common(int sig, struct siginfo *si, mcontext_t *mc)
{
	struct uml_pt_regs r;

	r.is_user = 0;
	if (sig == SIGSEGV) {
		/* For segfaults, we want the data from the sigcontext. */
		get_regs_from_mc(&r, mc);
		GET_FAULTINFO_FROM_MC(r.faultinfo, mc);
	}

	/* enable signals if sig isn't IRQ signal */
	if ((sig != SIGIO) && (sig != SIGWINCH) && (sig != SIGCHLD))
		unblock_signals_trace();

	(*sig_info[sig])(linux_signo[sig], si, &r, mc);
}

/*
 * These are the asynchronous signals.  SIGPROF is excluded because we want to
 * be able to profile all of UML, not just the non-critical sections.  If
 * profiling is not thread-safe, then that is not my problem.  We can disable
 * profiling when SMP is enabled in that case.
 */
#define SIGIO_BIT 0
#define SIGIO_MASK (1 << SIGIO_BIT)

#define SIGALRM_BIT 1
#define SIGALRM_MASK (1 << SIGALRM_BIT)

#define SIGCHLD_BIT 2
#define SIGCHLD_MASK (1 << SIGCHLD_BIT)

#define SIGIPI_BIT 3
#define SIGIPI_MASK (1 << SIGIPI_BIT)

/* per CPU: see um_this_cpu() */
struct um_cpu_signals um_cpu_signals[CONFIG_NR_CPUS];
#define signals_pending (um_cpu_signals[um_this_cpu()].pending)
#define signals_active (um_cpu_signals[um_this_cpu()].active)
#if IS_ENABLED(CONFIG_UML_TIME_TRAVEL_SUPPORT)
static int signals_blocked, signals_blocked_pending;
#endif

/* SIGALRM bookkeeping, for the timer watchdog (timer_watchdog()) */
static void start_timer_watchdog(void);
static volatile unsigned long alrm_main, alrm_fwd, alrm_deferred,
	alrm_repend, alrm_handled;
/* per CPU: when the timer thread last sent SIGALRM, when it last ran */
static volatile long long alrm_sent_ns[CONFIG_NR_CPUS];
static volatile long long alrm_last_ns[CONFIG_NR_CPUS];

static void sig_handler(int sig, struct siginfo *si, mcontext_t *mc)
{
	int enabled = signals_enabled;

#if IS_ENABLED(CONFIG_UML_TIME_TRAVEL_SUPPORT)
	if ((signals_blocked ||
	     __atomic_load_n(&signals_blocked_pending, __ATOMIC_SEQ_CST)) &&
	    (sig == SIGIO)) {
		/* increment so unblock will do another round */
		__atomic_add_fetch(&signals_blocked_pending, 1,
				   __ATOMIC_SEQ_CST);
		return;
	}
#endif

	if (!enabled && (sig == SIGIO)) {
		/*
		 * In TT_MODE_EXTERNAL, need to still call time-travel
		 * handlers. This will mark signals_pending by itself
		 * (only if necessary.)
		 * Note we won't get here if signals are hard-blocked
		 * (which is handled above), in that case the hard-
		 * unblock will handle things.
		 */
		if (time_travel_mode == TT_MODE_EXTERNAL)
			sigio_run_timetravel_handlers();
		else
			signals_pending |= SIGIO_MASK;
		return;
	}

	if (!enabled && (sig == SIGCHLD)) {
		signals_pending |= SIGCHLD_MASK;
		return;
	}

	block_signals_trace();

	sig_handler_common(sig, si, mc);

	um_set_signals_trace(enabled);
}

static void timer_real_alarm_handler(mcontext_t *mc)
{
	struct uml_pt_regs regs;

	alrm_handled++;
	alrm_last_ns[uml_curr_cpu()] = os_nsecs();
	if (mc != NULL)
		get_regs_from_mc(&regs, mc);
	else
		memset(&regs, 0, sizeof(regs));
	timer_handler(SIGALRM, NULL, &regs);
}

static void timer_alarm_handler(int sig, struct siginfo *unused_si, mcontext_t *mc)
{
	int enabled;

	enabled = signals_enabled;
	if (!signals_enabled) {
		alrm_deferred++;
		signals_pending |= SIGALRM_MASK;
		return;
	}

	block_signals_trace();

	signals_active |= SIGALRM_MASK;

	timer_real_alarm_handler(mc);

	signals_active &= ~SIGALRM_MASK;

	um_set_signals_trace(enabled);
}

void deliver_alarm(void) {
    timer_alarm_handler(SIGALRM, NULL, NULL);
}

/* An IPI: os_send_ipi() (smp.c) */
static void ipi_sig_handler(int sig, struct siginfo *unused_si, mcontext_t *mc)
{
	int enabled = signals_enabled;

	if (!enabled) {
		signals_pending |= SIGIPI_MASK;
		return;
	}

	block_signals_trace();
	os_run_ipis();
	um_set_signals_trace(enabled);
}

void timer_set_signal_handler(void)
{
	set_handler(SIGALRM);
	start_timer_watchdog();
}

int os_signals_pending(void)
{
	return signals_pending != 0;
}

int timer_alarm_pending(void)
{
	return !!(signals_pending & SIGALRM_MASK);
}

void set_sigstack(void *sig_stack, int size)
{
	stack_t stack = {
		.ss_flags = 0,
		.ss_sp = sig_stack,
		.ss_size = size
	};

	if (sigaltstack(&stack, NULL) != 0)
		panic("enabling signal stack failed, errno = %d\n", errno);
}

static void sigusr1_handler(int sig, struct siginfo *unused_si, mcontext_t *mc)
{
	uml_pm_wake();
}

void register_pm_wake_signal(void)
{
	set_handler(SIGUSR1);
}

static void (*handlers[NSIG])(int sig, struct siginfo *si, mcontext_t *mc) = {
	[SIGSEGV] = sig_handler,
	[SIGBUS] = sig_handler,
	[SIGILL] = sig_handler,
	[SIGFPE] = sig_handler,
	[SIGTRAP] = sig_handler,

	[SIGIO] = sig_handler,
	[SIGWINCH] = sig_handler,
	/* SIGCHLD is only actually registered in seccomp mode. */
	[SIGCHLD] = sig_handler,
	[SIGALRM] = timer_alarm_handler,

	[SIGUSR1] = sigusr1_handler,
	[IPI_SIGNAL] = ipi_sig_handler,
};

/*
 * The threads that run the kernel, one per CPU: the process's first is
 * CPU 0 (and handles the device interrupts), the others are started by
 * os_start_cpu_thread().
 */
static pthread_t cpu_pthreads[CONFIG_NR_CPUS];
#define kernel_pthread cpu_pthreads[0]
/* only read on entry to a signal handler: no task switch can intervene */
static __thread int is_cpu_thread;
unsigned long um_cpu_slot;

void os_note_cpu_thread(int cpu)
{
	cpu_pthreads[cpu] = pthread_self();
	is_cpu_thread = 1;
	pthread_setspecific(um_cpu_slot, (void *)(long) cpu);
}

pthread_t os_cpu_thread(int cpu)
{
	return cpu_pthreads[cpu];
}

static void __attribute__((constructor)) note_kernel_pthread(void)
{
	pthread_key_t key;

	if (pthread_key_create(&key, NULL)) {
		fprintf(stderr, "uml: no pthread key for the CPU number\n");
		abort();
	}
	um_cpu_slot = key;
	/* um_this_cpu() reads the slot directly: check that it finds it */
	pthread_setspecific(key, (void *) 0x5a);
	if (IS_ENABLED(CONFIG_SMP) && um_this_cpu() != 0x5a) {
		fprintf(stderr, "uml: cannot read the CPU number from the "
			"thread's TSD\n");
		abort();
	}
	os_note_cpu_thread(0);
}

/*
 * Each CPU thread's host signal mask, outside handlers, for the UML
 * signals: CPU 0 takes all of them; the others block the device ones and
 * the PM wakeup (os_start_secondary()) and take their own SIGALRM and IPIs.
 * A handler that returns (sigreturn) on another CPU's thread than the one
 * it was entered on would install the first CPU's mask on the second: on
 * CPU 0, SIGIO blocked, so every later device interrupt is lost (a hung
 * system, all its tasks waiting for block I/O).  hard_handler() corrects
 * the mask it returns to, os_idle_sleep() checks the CPU's mask, and the
 * watchdog reports either.
 */
static const int uml_sigs[] = { SIGIO, SIGWINCH, SIGCHLD, SIGUSR1, SIGALRM,
				IPI_SIGNAL };
#define UML_SIGS_DEVICE 4	/* the first 4: blocked on CPUs other than 0 */
static volatile unsigned long mig_count, badidle_count;
static volatile int mig_sig, mig_from, mig_to, badidle_cpu;
static volatile unsigned int badidle_mask;

static int uml_sig_base_blocked(int cpu, int i)
{
	return cpu != 0 && i < UML_SIGS_DEVICE;
}

/*
 * Give *mask, a mask of CPU from's thread, to CPU to's thread: the UML
 * signals the base mask of from blocks or not are set as to's base mask
 * has them; those blocked beyond from's base (by a handler) stay blocked.
 */
static int move_mask(sigset_t *mask, int from, int to)
{
	int i, changed = 0;

	for (i = 0; i < (int)(sizeof(uml_sigs) / sizeof(uml_sigs[0])); i++) {
		int sig = uml_sigs[i];
		int blocked = sigismember(mask, sig);

		if (blocked && !uml_sig_base_blocked(from, i))
			continue;	/* blocked by more than the base */
		if (blocked == uml_sig_base_blocked(to, i))
			continue;
		if (uml_sig_base_blocked(to, i))
			sigaddset(mask, sig);
		else
			sigdelset(mask, sig);
		changed = 1;
	}
	return changed;
}

/* in os_idle_sleep(), outside any handler: *mask is CPU cpu's mask */
void os_check_base_mask(int cpu, sigset_t *mask)
{
	unsigned int was = *(unsigned int *)mask;
	int i;

	for (i = 0; i < (int)(sizeof(uml_sigs) / sizeof(uml_sigs[0])); i++)
		if (!sigismember(mask, uml_sigs[i]) !=
		    !uml_sig_base_blocked(cpu, i))
			break;
	if (i == (int)(sizeof(uml_sigs) / sizeof(uml_sigs[0])))
		return;
	for (i = 0; i < (int)(sizeof(uml_sigs) / sizeof(uml_sigs[0])); i++)
		if (uml_sig_base_blocked(cpu, i))
			sigaddset(mask, uml_sigs[i]);
		else
			sigdelset(mask, uml_sigs[i]);
	badidle_cpu = cpu;
	badidle_mask = was;
	badidle_count++;
}

/* the timer thread (time.c) sent this CPU its SIGALRM */
void os_timer_sent(int cpu)
{
	alrm_sent_ns[cpu] = os_nsecs();
}

static void hard_handler(int sig, siginfo_t *si, void *p)
{
	ucontext_t *uc = p;
	mcontext_t *mc = &uc->uc_mcontext;
	int save_errno = *__error();

	/*
	 * Process-directed signals (SIGIO, SIGCHLD, ...) may reach any thread
	 * that does not block them, including ones libSystem starts.  UML's
	 * signal state is per thread: pass them on to CPU 0, which handles
	 * device interrupts.  (The other CPUs block them; the timer thread
	 * sends each CPU its own SIGALRM.)
	 */
	if ((sig == SIGALRM || sig == SIGIO || sig == SIGWINCH ||
	     sig == SIGCHLD) && !is_cpu_thread) {
		if (sig == SIGALRM)
			alrm_fwd++;
		pthread_kill(kernel_pthread, sig);
		*__error() = save_errno;
		return;
	}
	if (sig == SIGALRM)
		alrm_main++;
	{
		int cpu_in = um_this_cpu(), cpu_out;

		(*handlers[sig])(sig, (struct siginfo *)si, mc);
		/* the handler slept, and its task woke on another CPU */
		cpu_out = um_this_cpu();
		if (cpu_out != cpu_in) {
			move_mask(&uc->uc_sigmask, cpu_in, cpu_out);
			mig_sig = sig;
			mig_from = cpu_in;
			mig_to = cpu_out;
			mig_count++;
		}
	}

	*__error() = save_errno;
}

/*
 * The clock events are one-shot timers: if a SIGALRM is ever lost, nothing
 * arms the timer again and every sleeper on that CPU sleeps forever (seen
 * with GNOME).  Every second, for each CPU, if a SIGALRM was sent and has
 * not been handled for a second, or (CPU 0) no timer interrupt has run for
 * a while and its timer is not armed, report the SIGALRM bookkeeping and
 * deliver one: a spurious timer interrupt is harmless, the kernel just
 * programs the next event.
 */
static void *timer_watchdog(void *unused)
{
	static unsigned int ipi_seen[CONFIG_NR_CPUS];
	unsigned long stalls = 0, ipi_stalls = 0;
	unsigned long mig_seen = 0, badidle_seen = 0;
	int cpu;

	for (;;) {
		sleep(1);
		if (mig_count != mig_seen) {
			mig_seen = mig_count;
			fprintf(stderr, "uml: signal %d handler entered on CPU %d "
				"returned on CPU %d: mask corrected (%lu times)\n", mig_sig,
				mig_from, mig_to, mig_seen);
		}
		if (badidle_count != badidle_seen) {
			badidle_seen = badidle_count;
			fprintf(stderr, "uml: CPU %d idled with host mask %#x, "
				"not its own: corrected (%lu times)\n", badidle_cpu,
				badidle_mask, badidle_seen);
		}
		/*
		 * An IPI pending for a second (os_send_ipi() signals only
		 * when the word was empty): report the CPU's signal state and
		 * signal it again.
		 */
		for (cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
			unsigned int ipi = os_ipi_pending(cpu);

			if (ipi && ipi_seen[cpu] && cpu_pthreads[cpu]) {
				if (ipi_stalls++ < 20)
					fprintf(stderr, "uml: CPU %d IPIs 0x%x "
						"pending for a second (signals "
						"enabled %d pending 0x%x): "
						"signalling it again\n", cpu, ipi,
						um_cpu_signals[cpu].enabled,
						um_cpu_signals[cpu].pending);
				pthread_kill(cpu_pthreads[cpu], IPI_SIGNAL);
			}
			ipi_seen[cpu] = ipi;
		}
		for (cpu = 0; cpu < CONFIG_NR_CPUS; cpu++) {
			long long now = os_nsecs(), last = alrm_last_ns[cpu];
			long long sent = alrm_sent_ns[cpu];
			bool lost = sent > last && now - sent > 1000000000LL;

			if (!cpu_pthreads[cpu])
				continue;
			if (!lost && (cpu || now - last < 3 * 1000000000LL ||
				      os_timer_armed(cpu)))
				continue;
			if (stalls++ < 20)
				fprintf(stderr, "uml: CPU %d timer stalled %lld "
					"ms (%s); SIGALRM main %lu fwd %lu "
					"deferred %lu repend %lu handled %lu: "
					"restarting it\n", cpu,
					(now - last) / 1000000,
					lost ? "SIGALRM lost" : "timer disarmed",
					alrm_main, alrm_fwd, alrm_deferred,
					alrm_repend, alrm_handled);
			alrm_last_ns[cpu] = now;
			pthread_kill(cpu_pthreads[cpu], SIGALRM);
		}
	}
	return NULL;
}

static void start_timer_watchdog(void)
{
	pthread_t t;
	sigset_t all, old;

	/* the thread blocks all signals: they go to the kernel thread */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	alrm_last_ns[0] = os_nsecs();
	pthread_create(&t, NULL, timer_watchdog, NULL);
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}

void set_handler(int sig)
{
	struct sigaction action;
	int flags = SA_SIGINFO | SA_ONSTACK;
	sigset_t sig_mask;

	action.sa_sigaction = hard_handler;

	/* block irq ones */
	sigemptyset(&action.sa_mask);
	sigaddset(&action.sa_mask, SIGIO);
	sigaddset(&action.sa_mask, SIGWINCH);
	sigaddset(&action.sa_mask, SIGALRM);
	sigaddset(&action.sa_mask, IPI_SIGNAL);
	/*
	 * And SIGCHLD (which Linux's UML blocks only with seccomp): its
	 * handler, like the others, updates signals_pending, which is not
	 * atomic.
	 */
	sigaddset(&action.sa_mask, SIGCHLD);

	if (sig == SIGSEGV)
		flags |= SA_NODEFER;

	if (sigismember(&action.sa_mask, sig))
		flags |= SA_RESTART; /* if it's an irq signal */

	action.sa_flags = flags;
	if (sigaction(sig, &action, NULL) < 0)
		panic("sigaction failed - errno = %d\n", errno);

	sigemptyset(&sig_mask);
	sigaddset(&sig_mask, sig);
	if (sigprocmask(SIG_UNBLOCK, &sig_mask, NULL) < 0)
		panic("sigprocmask failed - errno = %d\n", errno);
}

void send_sigio_to_self(void)
{
	kill(os_getpid(), SIGIO);
}

int change_sig(int signal, int on)
{
	sigset_t sigset;

	sigemptyset(&sigset);
	sigaddset(&sigset, signal);
	if (sigprocmask(on ? SIG_UNBLOCK : SIG_BLOCK, &sigset, NULL) < 0)
		return -errno;

	return 0;
}

static inline void __block_signals(void)
{
	if (!signals_enabled)
		return;

	os_local_ipi_disable();
	barrier();
	signals_enabled = 0;
}

static inline void __unblock_signals(void)
{
	if (signals_enabled)
		return;

	signals_enabled = 1;
	barrier();
	os_local_ipi_enable();
}

void block_signals(void)
{
	__block_signals();
	/*
	 * This must return with signals disabled, so this barrier
	 * ensures that writes are flushed out before the return.
	 * This might matter if gcc figures out how to inline this and
	 * decides to shuffle this code into the caller.
	 */
	barrier();
}

void unblock_signals(void)
{
	int save_pending;

	if (signals_enabled == 1)
		return;

	__unblock_signals();

#if IS_ENABLED(CONFIG_UML_TIME_TRAVEL_SUPPORT)
	deliver_time_travel_irqs();
#endif

	/*
	 * We loop because the IRQ handler returns with interrupts off.  So,
	 * interrupts may have arrived and we need to re-enable them and
	 * recheck signals_pending.
	 */
	while (1) {
		/*
		 * Save and reset save_pending after enabling signals.  This
		 * way, signals_pending won't be changed while we're reading it.
		 *
		 * Setting signals_enabled and reading signals_pending must
		 * happen in this order, so have the barrier here.
		 */
		barrier();

		save_pending = signals_pending;
		if (save_pending == 0)
			return;

		signals_pending = 0;

		/*
		 * We have pending interrupts, so disable signals, as the
		 * handlers expect them off when they are called.  They will
		 * be enabled again above. We need to trace this, as we're
		 * expected to be enabling interrupts already, but any more
		 * tracing that happens inside the handlers we call for the
		 * pending signals will mess up the tracing state.
		 */
		__block_signals();
		um_trace_signals_off();

		/*
		 * Deal with SIGIO first because the alarm handler might
		 * schedule, leaving the pending SIGIO stranded until we come
		 * back here.
		 *
		 * SIGIO's handler doesn't use siginfo or mcontext,
		 * so they can be NULL.
		 */
		if (save_pending & SIGIO_MASK)
			sig_handler_common(SIGIO, NULL, NULL);

		if (save_pending & SIGCHLD_MASK) {
			struct uml_pt_regs regs = {};

			sigchld_handler(SIGCHLD, NULL, &regs, NULL);
		}

		if (save_pending & SIGIPI_MASK)
			os_run_ipis();

		/*
		 * Do not reenter the handler, but do not drop the alarm
		 * either: inside the handler (softirqs run with signals on),
		 * a short one-shot timer the handler just programmed can
		 * fire, and as the timer is one-shot, losing its SIGALRM
		 * stops the clock for good (sleepers never wake).  Leave it
		 * pending: the handler's own unblock_signals() runs it once
		 * signals_active is clear again.
		 */
		if (save_pending & SIGALRM_MASK) {
			if (!(signals_active & SIGALRM_MASK))
				timer_real_alarm_handler(NULL);
			else {
				alrm_repend++;
				signals_pending |= SIGALRM_MASK;
			}
		}

		/* Rerun the loop only if there is still pending SIGIO and not in TIMER handler */

		if (!(signals_pending & SIGIO_MASK) && (signals_active & SIGALRM_MASK))
			return;

		/* Re-enable signals and trace that we're doing so. */
		um_trace_signals_on();
		__unblock_signals();
	}
}

int um_get_signals(void)
{
	return signals_enabled;
}

int um_set_signals(int enable)
{
	int ret;
	if (signals_enabled == enable)
		return enable;

	ret = signals_enabled;
	if (enable)
		unblock_signals();
	else block_signals();

	return ret;
}

int um_set_signals_trace(int enable)
{
	int ret;
	if (signals_enabled == enable)
		return enable;

	ret = signals_enabled;
	if (enable)
		unblock_signals_trace();
	else
		block_signals_trace();

	return ret;
}

#if IS_ENABLED(CONFIG_UML_TIME_TRAVEL_SUPPORT)
void mark_sigio_pending(void)
{
	/*
	 * It would seem that this should be atomic so
	 * it isn't a read-modify-write with a signal
	 * that could happen in the middle, losing the
	 * value set by the signal.
	 *
	 * However, this function is only called when in
	 * time-travel=ext simulation mode, in which case
	 * the only signal ever pending is SIGIO, which
	 * is blocked while this can be called, and the
	 * timer signal (SIGALRM) cannot happen.
	 */
	signals_pending |= SIGIO_MASK;
}

void block_signals_hard(void)
{
	signals_blocked++;
	barrier();
}

void unblock_signals_hard(void)
{
	static bool unblocking;

	if (!signals_blocked)
		panic("unblocking signals while not blocked");

	if (--signals_blocked)
		return;
	/*
	 * Must be set to 0 before we check pending so the
	 * SIGIO handler will run as normal unless we're still
	 * going to process signals_blocked_pending.
	 */
	barrier();

	/*
	 * Note that block_signals_hard()/unblock_signals_hard() can be called
	 * within the unblock_signals()/sigio_run_timetravel_handlers() below.
	 * This would still be prone to race conditions since it's actually a
	 * call _within_ e.g. vu_req_read_message(), where we observed this
	 * issue, which loops. Thus, if the inner call handles the recorded
	 * pending signals, we can get out of the inner call with the real
	 * signal hander no longer blocked, and still have a race. Thus don't
	 * handle unblocking in the inner call, if it happens, but only in
	 * the outermost call - 'unblocking' serves as an ownership for the
	 * signals_blocked_pending decrement.
	 */
	if (unblocking)
		return;
	unblocking = true;

	while (__atomic_load_n(&signals_blocked_pending, __ATOMIC_SEQ_CST)) {
		if (signals_enabled) {
			/* signals are enabled so we can touch this */
			signals_pending |= SIGIO_MASK;
			/*
			 * this is a bit inefficient, but that's
			 * not really important
			 */
			block_signals();
			unblock_signals();
		} else {
			/*
			 * we need to run time-travel handlers even
			 * if not enabled
			 */
			sigio_run_timetravel_handlers();
		}

		/*
		 * The decrement of signals_blocked_pending must be atomic so
		 * that the signal handler will either happen before or after
		 * the decrement, not during a read-modify-write:
		 *  - If it happens before, it can increment it and we'll
		 *    decrement it and do another round in the loop.
		 *  - If it happens after it'll see 0 for both signals_blocked
		 *    and signals_blocked_pending and thus run the handler as
		 *    usual (subject to signals_enabled, but that's unrelated.)
		 *
		 * Note that a call to unblock_signals_hard() within the calls
		 * to unblock_signals() or sigio_run_timetravel_handlers() above
		 * will do nothing due to the 'unblocking' state, so this cannot
		 * underflow as the only one decrementing will be the outermost
		 * one.
		 */
		if (__atomic_sub_fetch(&signals_blocked_pending, 1,
				       __ATOMIC_SEQ_CST) < 0)
			panic("signals_blocked_pending underflow");
	}

	unblocking = false;
}
#endif
