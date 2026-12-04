// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2015 Thomas Meyer (thomas@m3y3r.de)
 * Copyright (C) 2002 - 2007 Jeff Dike (jdike@{addtoit,linux.intel}.com)
 */

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <init.h>
#include <longjmp.h>
#include <os.h>
#include <skas/skas.h>

/* Preempt the UML process running in stub pid (see skas/process.c) */
void os_alarm_process(int pid)
{
	if (pid <= 0)
		return;

	um_stub_alarm(pid);
}

void os_kill_process(int pid, int reap_child)
{
	if (pid <= 0)
		return;

	/* Block signals until child is reaped */
	block_signals();

	kill(pid, SIGKILL);
	if (reap_child)
		CATCH_EINTR(waitpid(pid, NULL, 0));

	unblock_signals();
}

/* Kill off a ptraced child by all means available.  kill it normally first,
 * then PTRACE_KILL it, then PTRACE_CONT it in case it's in a run state from
 * which it can't exit directly.
 */

/* Kill a UML process's stub, releasing what the kernel holds of it */
void os_kill_ptraced_process(int pid, int reap_child)
{
	if (pid <= 0)
		return;

	/* Block signals until child is reaped */
	block_signals();
	um_stub_kill(pid, reap_child);
	unblock_signals();
}

pid_t os_reap_child(void)
{
	int status;

	/* Try to reap a child */
	return waitpid(-1, &status, WNOHANG);
}

/* Don't use the glibc version, which caches the result in TLS. It misses some
 * syscalls, and also breaks with clone(), which does not unshare the TLS.
 */

int os_getpid(void)
{
	return getpid();
}

int os_map_memory(void *virt, int fd, unsigned long long off, unsigned long len,
		  int r, int w, int x)
{
	void *loc;
	int prot;

	prot = (r ? PROT_READ : 0) | (w ? PROT_WRITE : 0) |
		(x ? PROT_EXEC : 0);
	if (os_is_mem_file(fd))
		return os_mem_file_map(fd, virt, off, len, prot);
	/* macOS maps nothing writable and executable at once */
	if (w)
		prot &= ~PROT_EXEC;

	loc = mmap64((void *) virt, len, prot, MAP_SHARED | MAP_FIXED,
		     fd, off);
	if (loc == MAP_FAILED)
		return -errno;
	return 0;
}

int os_protect_memory(void *addr, unsigned long len, int r, int w, int x)
{
	int prot = ((r ? PROT_READ : 0) | (w ? PROT_WRITE : 0) |
		    (x ? PROT_EXEC : 0));

	if (w)
		prot &= ~PROT_EXEC;

	if (mprotect(addr, len, prot) < 0)
		return -errno;

	return 0;
}

int os_unmap_memory(void *addr, int len)
{
	int err;

	err = munmap(addr, len);
	if (err < 0)
		return -errno;
	return 0;
}

#ifndef MADV_REMOVE
#define MADV_REMOVE KERNEL_MADV_REMOVE
#endif

int os_drop_memory(void *addr, int length)
{
	int err;

	/* no MADV_REMOVE on macOS (a shared file mapping can't drop pages) */
	return -EOPNOTSUPP;
}

int __init can_drop_memory(void)
{
	return 0;
}

void init_new_thread_signals(void)
{
	set_handler(SIGSEGV);
	set_handler(SIGTRAP);
	set_handler(SIGFPE);
	set_handler(SIGILL);
	set_handler(SIGBUS);
	signal(SIGHUP, SIG_IGN);
	set_handler(SIGIO);
	/* We (currently) only use the child reaper IRQ in seccomp mode */
	if (using_seccomp)
		set_handler(SIGCHLD);
	signal(SIGWINCH, SIG_IGN);
}

void os_set_pdeathsig(void)
{
	/* no parent-death signal on macOS */
}

/* futexes via the Darwin ulock calls (libSystem, private but stable) */
extern int __ulock_wait(uint32_t operation, void *addr, uint64_t value,
			uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void *addr, uint64_t wake_value);
#define UL_COMPARE_AND_WAIT	1
#define ULF_WAKE_ALL		0x00000100
#define ULF_NO_ERRNO		0x01000000

int os_futex_wait(void *uaddr, unsigned int val)
{
	int r = __ulock_wait(UL_COMPARE_AND_WAIT | ULF_NO_ERRNO, uaddr, val, 0);

	return r < 0 ? -um_darwin_to_linux_errno(-r) : r;
}

int os_futex_wake(void *uaddr)
{
	int r = __ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL | ULF_NO_ERRNO,
			     uaddr, 0);

	/* nobody waiting is not an error for a futex wake */
	if (r == -2)
		return 0;
	return r < 0 ? -um_darwin_to_linux_errno(-r) : r;
}
