// SPDX-License-Identifier: GPL-2.0
/*
 * errno for the host side of UML on macOS, in Linux numbering.
 * Reading errno translates the real (Darwin) errno; a store to it only
 * changes this thread's copy, so code that must change the real errno
 * uses *__error().
 */
#include <sys/errno.h>
#include "errno_map.h"

static __thread int um_errno_slot;

int *__um_errno(void)
{
	int e = *__error();

	if (e >= 0 && e < (int)sizeof(darwin_to_linux_errno))
		e = darwin_to_linux_errno[e];
	um_errno_slot = e;
	return &um_errno_slot;
}

int um_darwin_to_linux_errno(int e)
{
	if (e >= 0 && e < (int)sizeof(darwin_to_linux_errno))
		return darwin_to_linux_errno[e];
	return e;
}
