/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Register indices and host constants shared by the kernel and the macOS host
 * side.  On x86 these are generated from the host's <sys/user.h>; the arm64
 * UML "host register" layout is simply Linux arm64's user_pt_regs followed
 * by a few UML-private slots, so it is fixed here.
 */
#ifndef __UM_ARM64_USER_CONSTANTS_H
#define __UM_ARM64_USER_CONSTANTS_H

#define HOST_X0		0	/* x0 .. x30 are 0 .. 30 */
#define HOST_FP		29
#define HOST_LR		30
#define HOST_SP		31
#define HOST_PC		32
#define HOST_PSTATE	33
#define HOST_ORIG_X0	34	/* syscall arg 0, for restarts */
#define HOST_SYSCALLNO	35	/* x8 at syscall entry */
#define HOST_TLS	36	/* tpidr_el0 */
#define HOST_IP		HOST_PC

#define UM_FRAME_SIZE	(40 * 8)

/* Same values on Linux and Darwin */
#define UM_POLLIN	0x1
#define UM_POLLPRI	0x2
#define UM_POLLOUT	0x4
#define UM_PROT_READ	0x1
#define UM_PROT_WRITE	0x2
#define UM_PROT_EXEC	0x4

#endif
