// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2015 Anton Ivanov (aivanov@{brocade.com,kot-begemot.co.uk})
 * Copyright (C) 2015 Thomas Meyer (thomas@m3y3r.de)
 * Copyright (C) 2012-2014 Cisco Systems
 * Copyright (C) 2000 - 2007 Jeff Dike (jdike{addtoit,linux.intel}.com)
 */

#include <stddef.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <sys/time.h>
#include <sys/event.h>
#include <pthread.h>
#include <kern_util.h>
#include <os.h>
#include <smp.h>
#include <string.h>
#include "internal.h"

static inline long long timespec_to_ns(const struct timespec *ts)
{
	return ((long long) ts->tv_sec * UM_NSEC_PER_SEC) + ts->tv_nsec;
}

long long os_persistent_clock_emulation(void)
{
	struct timespec realtime_tp;

	clock_gettime(CLOCK_REALTIME, &realtime_tp);
	return timespec_to_ns(&realtime_tp);
}

/*
 * macOS has no POSIX timer_create(), and the process's ITIMER_REAL is one
 * timer for the whole process.  Each CPU's clock event device is instead a
 * kqueue timer (ident: the CPU number) on timer_kq; a timer thread waits on
 * it and sends the CPU's thread a SIGALRM when its timer expires.
 * NOTE_CRITICAL: no timer coalescing (the default leeway would add up to
 * milliseconds to short sleeps).
 */
static int timer_kq = -1;
static int timer_err;
static pthread_once_t timer_once = PTHREAD_ONCE_INIT;
static volatile int timer_armed[CONFIG_NR_CPUS];

static void *timer_thread(void *unused)
{
	struct kevent ev[8];
	int i, n;

	for (;;) {
		n = kevent(timer_kq, NULL, 0, ev, 8, NULL);
		if (n < 0 && errno != EINTR)
			break;
		for (i = 0; i < n; i++) {
			int cpu = ev[i].ident;

			if (ev[i].filter != EVFILT_TIMER ||
			    cpu < 0 || cpu >= CONFIG_NR_CPUS)
				continue;
			if (ev[i].flags & EV_ONESHOT)
				timer_armed[cpu] = 0;
			os_timer_sent(cpu);
			pthread_kill(os_cpu_thread(cpu), SIGALRM);
		}
	}
	return NULL;
}

static void timer_start(void)
{
	sigset_t all, old;
	pthread_t t;

	timer_kq = kqueue();
	if (timer_kq < 0) {
		timer_err = -errno;
		return;
	}
	/* the thread blocks every signal: they are for the CPU threads */
	sigfillset(&all);
	pthread_sigmask(SIG_SETMASK, &all, &old);
	timer_err = -um_darwin_to_linux_errno(pthread_create(&t, NULL,
							     timer_thread, NULL));
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}

int os_timer_create(void)
{
	pthread_once(&timer_once, timer_start);
	return timer_err;
}

static int set_timer(int cpu, unsigned long long nsecs, int oneshot)
{
	struct kevent ev;

	/* a zero interval would fire at once, or never: at least 1us */
	if (nsecs < 1000)
		nsecs = 1000;
	timer_armed[cpu] = 1;
	EV_SET(&ev, cpu, EVFILT_TIMER, EV_ADD | EV_ENABLE |
	       (oneshot ? EV_ONESHOT : 0), NOTE_NSECONDS | NOTE_CRITICAL,
	       nsecs, NULL);
	if (kevent(timer_kq, &ev, 1, NULL, 0, NULL) < 0)
		return -errno;
	return 0;
}

int os_timer_set_interval(int cpu, unsigned long long nsecs)
{
	return set_timer(cpu, nsecs, 0);
}

int os_timer_one_shot(int cpu, unsigned long long nsecs)
{
	return set_timer(cpu, nsecs, 1);
}

void os_timer_disable(int cpu)
{
	struct kevent ev;

	timer_armed[cpu] = 0;
	EV_SET(&ev, cpu, EVFILT_TIMER, EV_DELETE, 0, 0, NULL);
	kevent(timer_kq, &ev, 1, NULL, 0, NULL);	/* ENOENT: not armed */
}

/* for the watchdog (signal.c): a one-shot timer set and not yet expired */
int os_timer_armed(int cpu)
{
	return timer_armed[cpu];
}

/*
 * The guest's clock (its clocksource, so CLOCK_MONOTONIC and every timer
 * in it) stops while the Mac sleeps, as Linux's monotonic clock does over
 * a suspend: CLOCK_UPTIME_RAW, like the kqueue timers of the clock events.
 * The Mac's CLOCK_MONOTONIC goes on counting through sleep, and with it a
 * guest woke to find minutes or hours gone at once: systemd killed its
 * services for missed watchdog pings, RCU reported stalls, and so on.
 * The wall clock is put right after a sleep (hostsleep.c, os_slept_ns()).
 */
long long os_nsecs(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* How long the Mac has slept since it started: time counted by
 * CLOCK_MONOTONIC_RAW but not by CLOCK_UPTIME_RAW */
long long os_slept_ns(void)
{
	long long up = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
	long long all = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);

	return all - up;
}

void os_idle_prepare(void)
{
}

void os_idle_sleep(void)
{
	sigset_t set, old;

	/*
	 * Block the wakeup signals while checking whether to sleep, then
	 * sleep with them unblocked: sigsuspend() closes the race.  The
	 * handlers only mark the signal pending (IRQs are off here).
	 */
	sigemptyset(&set);
	sigaddset(&set, SIGALRM);
	sigaddset(&set, SIGIO);
	sigaddset(&set, IPI_SIGNAL);
	pthread_sigmask(SIG_BLOCK, &set, &old);
	/* outside any handler here: the CPU's own mask (see signal.c) */
	os_check_base_mask(um_this_cpu(), &old);

	if (!uml_need_resched() && !timer_alarm_pending() &&
	    !os_signals_pending())
		sigsuspend(&old);

	pthread_sigmask(SIG_SETMASK, &old, NULL);
}
