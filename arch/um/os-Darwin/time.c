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
 * macOS has no POSIX timer_create(): the (single, non-SMP) UML clock event
 * device is the process's ITIMER_REAL, which raises SIGALRM.
 */
int os_timer_create(void)
{
	return 0;
}

static int set_itimer(unsigned long long value, unsigned long long interval)
{
	struct itimerval it;

	/* a zero it_value would disarm the timer: round up to 1us */
	if (value < 1000)
		value = 1000;
	it.it_value.tv_sec = value / UM_NSEC_PER_SEC;
	it.it_value.tv_usec = (value % UM_NSEC_PER_SEC) / 1000;
	it.it_interval.tv_sec = interval / UM_NSEC_PER_SEC;
	it.it_interval.tv_usec = (interval % UM_NSEC_PER_SEC) / 1000;
	if (interval && !it.it_interval.tv_sec && !it.it_interval.tv_usec)
		it.it_interval.tv_usec = 1;
	if (setitimer(ITIMER_REAL, &it, NULL) < 0)
		return -errno;
	return 0;
}

int os_timer_set_interval(int cpu, unsigned long long nsecs)
{
	return set_itimer(nsecs, nsecs);
}

int os_timer_one_shot(int cpu, unsigned long long nsecs)
{
	set_itimer(nsecs, 0);
	return 0;
}

void os_timer_disable(int cpu)
{
	struct itimerval it;

	memset(&it, 0, sizeof(it));
	setitimer(ITIMER_REAL, &it, NULL);
}

long long os_nsecs(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return timespec_to_ns(&ts);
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
	sigprocmask(SIG_BLOCK, &set, &old);

	if (!uml_need_resched() && !timer_alarm_pending() &&
	    !os_signals_pending())
		sigsuspend(&old);

	sigprocmask(SIG_SETMASK, &old, NULL);
}
