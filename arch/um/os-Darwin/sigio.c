// SPDX-License-Identifier: GPL-2.0
/*
 * On Linux, fds that cannot raise SIGIO themselves get a helper thread
 * that polls them and writes to a pipe that can.  On macOS every IRQ fd is
 * watched through the kqueue in irq.c, whose watcher thread raises SIGIO,
 * so nothing here needs a workaround.
 */
#include <os.h>
#include <init.h>

int __add_sigio_fd(int fd)
{
	return 0;
}

int add_sigio_fd(int fd)
{
	return 0;
}

int __ignore_sigio_fd(int fd)
{
	return 0;
}

int ignore_sigio_fd(int fd)
{
	return 0;
}

void sigio_broken(void)
{
}

void maybe_sigio_broken(int fd)
{
}

void __init os_check_bugs(void)
{
}
