// SPDX-License-Identifier: GPL-2.0
/*
 * Early host checks for UML on macOS.
 *
 * On Linux this probes ptrace (PTRACE_SYSEMU) or seccomp for running UML
 * processes.  On macOS, UML processes are host processes whose system calls
 * and faults arrive as Mach exceptions, which need no probing.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <init.h>
#include <os.h>
#include <kern_util.h>
#include <mem_user.h>
#include <skas.h>
#include "internal.h"

static void __init check_coredump_limit(void)
{
	struct rlimit lim;
	int err = getrlimit(RLIMIT_CORE, &lim);

	if (err) {
		perror("Getting core dump limit");
		return;
	}

	os_info("Core dump limits :\n\tsoft - ");
	if (lim.rlim_cur == RLIM_INFINITY)
		os_info("NONE\n");
	else
		os_info("%llu\n", (unsigned long long)lim.rlim_cur);

	os_info("\thard - ");
	if (lim.rlim_max == RLIM_INFINITY)
		os_info("NONE\n");
	else
		os_info("%llu\n", (unsigned long long)lim.rlim_max);
}

void __init get_host_cpu_features(
		void (*flags_helper_func)(char *line),
		void (*cache_helper_func)(char *line))
{
	char line[64];
	long linesize = 0;
	size_t len = sizeof(linesize);

	/* /proc/cpuinfo-style lines for the kernel's parsers */
	if (sysctlbyname("hw.cachelinesize", &linesize, &len, NULL, 0) == 0 &&
	    linesize > 0) {
		snprintf(line, sizeof(line), "cache_alignment\t: %ld\n",
			 linesize);
		cache_helper_func(line);
	}
}

void __init os_early_checks(void)
{
	/* Print out the core dump limits early */
	check_coredump_limit();

	/*
	 * Need to check this early because mmapping happens before the
	 * kernel is running.
	 */
	check_tmpexec();
}
