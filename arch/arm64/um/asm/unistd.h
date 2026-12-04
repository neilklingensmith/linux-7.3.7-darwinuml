/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_UNISTD_H
#define __UM_ARM64_UNISTD_H
#define __ARCH_WANT_SYS_CLONE
#define __ARCH_WANT_SYS_CLONE3
#define __ARCH_WANT_NEW_STAT
#include <asm/unistd_64.h>
#define NR_syscalls (__NR_syscalls)
#endif
