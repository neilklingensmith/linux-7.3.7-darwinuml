// SPDX-License-Identifier: GPL-2.0
/*
 * The Mac's sleep, seen from the guest (kernel side).
 *
 * The guest's clocksource (os_nsecs()) stops while the Mac sleeps, as a
 * Linux machine's monotonic clock does over a suspend, so no timer in the
 * guest finds its deadline long past on wake.  Its wall clock would then
 * fall behind by every sleep: once a second this compares how long the Mac
 * has slept (os_slept_ns()) with last time, and after a sleep sets the
 * wall clock from the Mac's.  (A resuming Linux also adds the sleep to
 * CLOCK_BOOTTIME; that needs PM_SLEEP's timekeeping_inject_sleeptime64(),
 * which UML has not, so here CLOCK_BOOTTIME stops during sleep too.)
 */
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/time64.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>
#include <os.h>

/* shorter gaps are the two clock reads' jitter, not sleep */
#define SLEEP_MIN_NS	(100 * NSEC_PER_MSEC)

static long long slept_seen;

static void hostsleep_check(struct work_struct *work);
static DECLARE_DELAYED_WORK(hostsleep_work, hostsleep_check);

static void hostsleep_check(struct work_struct *work)
{
	long long slept = os_slept_ns();

	if (slept - slept_seen >= SLEEP_MIN_NS) {
		struct timespec64 ts = ns_to_timespec64(os_persistent_clock_emulation());
		long long gap = slept - slept_seen;
		int err = do_settimeofday64(&ts);

		pr_info("host slept %lld.%03lld s: wall clock set from the host's%s\n",
			gap / NSEC_PER_SEC, (gap % NSEC_PER_SEC) / NSEC_PER_MSEC,
			err ? " (failed)" : "");
	}
	slept_seen = slept;
	queue_delayed_work(system_power_efficient_wq, &hostsleep_work, HZ);
}

static int __init hostsleep_init(void)
{
	slept_seen = os_slept_ns();
	queue_delayed_work(system_power_efficient_wq, &hostsleep_work, HZ);
	return 0;
}
late_initcall(hostsleep_init);
