/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Force-included into every host-side (Mach-O) source of UML on macOS.
 * Small Linux-isms the shared UML headers and drivers expect.
 */
#ifndef __UM_DARWIN_H
#define __UM_DARWIN_H

#ifndef __ASSEMBLER__
#include <sys/types.h>
#include <signal.h>
#include "linux_errno.h"

/* UML's handlers take "struct siginfo *": on the host it is Darwin's. */
#define siginfo __siginfo

#ifndef TEMP_FAILURE_RETRY
#define TEMP_FAILURE_RETRY(expr) ({ long __r; do __r = (long)(expr); \
	while (__r == -1L && errno == EINTR); __r; })
#endif

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#define mmap64 mmap
/* clone() flag a caller passes to run_helper_thread(), which forks */
#define CLONE_FILES 0x00000400
#define open64 open
#define lseek64 lseek
#define pread64 pread
#define pwrite64 pwrite
#define off64_t off_t

/* The Linux uapi/linux/kernel.h pulls in sysinfo etc; not needed here */
#define _LINUX_KERNEL_H

/* host-side entry points of the macOS layer itself */
int um_darwin_to_linux_errno(int e);
int os_signals_pending(void);
int os_is_mem_file(int fd);
int os_mem_file_map(int fd, void *virt, unsigned long long off,
		    unsigned long len, int prot);
int os_mem_file_rw(int fd, void *buf, int len, int write);
int os_mem_file_seek(int fd, unsigned long long offset);
void *os_mem_file_ptr(int fd, unsigned long long off);
unsigned int os_mem_file_entry(int fd);
void um_stub_alarm(int pid);
/* argv[1] that starts the program as a stub process */
#define UM_STUB_ARG "--uml-stub-process"
void um_stub_main(void) __attribute__((noreturn));
void um_stub_kill(int pid, int reap);
void os_info_str(const char *s);
void os_warn_str(const char *s);
int uml_load_kernel(void);
#endif

#endif
