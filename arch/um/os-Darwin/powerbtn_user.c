// SPDX-License-Identifier: GPL-2.0
/*
 * A power button for the host (host side): SIGTERM writes a byte to a
 * pipe the kernel reads from an IRQ (powerbtn.c), which powers the guest
 * off in order.  A second SIGTERM ends the process, with the default
 * action.  Until the kernel arms it, SIGTERM keeps main.c's handler
 * (last_ditch_exit()): early in boot there is no one to shut down.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <os.h>

static int power_pipe[2] = { -1, -1 };
static volatile sig_atomic_t presses;

static void power_signal(int sig)
{
	int saved = errno;
	char c = 1;

	if (presses++) {
		signal(SIGTERM, SIG_DFL);
		raise(SIGTERM);
	}
	if (write(power_pipe[1], &c, 1) < 0)
		;	/* full: a press is already waiting */
	errno = saved;
}

int os_power_button(void)
{
	int i;

	if (pipe(power_pipe) < 0)
		return -errno;
	for (i = 0; i < 2; i++) {
		fcntl(power_pipe[i], F_SETFL, O_NONBLOCK);
		fcntl(power_pipe[i], F_SETFD, FD_CLOEXEC);
	}
	return power_pipe[0];
}

void os_power_button_arm(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = power_signal;
	sa.sa_flags = SA_RESTART;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGTERM, &sa, NULL);
}
