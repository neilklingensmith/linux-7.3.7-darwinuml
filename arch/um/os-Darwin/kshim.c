// SPDX-License-Identifier: GPL-2.0
/*
 * Kernel-side half of the macOS host interface.
 *
 * vmlinux is AAPCS64 code and the host program is Darwin arm64 code.  The
 * two ABIs agree on everything UML's host interface uses except variadic
 * functions (Darwin passes all variadic arguments on the stack), so the
 * variadic host functions are implemented here, on the kernel side, by
 * formatting the message and handing a plain string to the host.
 */
#include <linux/kernel.h>
#include <linux/stdarg.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/init.h>
#include <os.h>
#include <init.h>

extern void os_info_str(const char *s);
extern void os_warn_str(const char *s);

void os_info(const char *fmt, ...)
{
	char buf[256];
	va_list args;

	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	os_info_str(buf);
}

void os_warn(const char *fmt, ...)
{
	char buf[256];
	va_list args;

	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	os_warn_str(buf);
}

/*
 * printf() for the few places the UML kernel writes straight to the host's
 * stdout (--help, --version, kmsg_dump).
 */
extern void os_write_stdout(const char *s);

int printf(const char *fmt, ...)
{
	static char buf[4096];
	static DEFINE_RAW_SPINLOCK(lock);
	unsigned long flags;
	va_list args;
	int n;

	raw_spin_lock_irqsave(&lock, flags);
	va_start(args, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	os_write_stdout(buf);
	raw_spin_unlock_irqrestore(&lock, flags);
	return n;
}

/* __initcall()s in the host objects: they live in a Mach-O section. */
static int __init run_host_initcalls(void)
{
	void *s, *e;
	initcall_t *p;

	uml_host_table(UML_HOST_TAB_INITCALL, &s, &e);
	for (p = s; p < (initcall_t *)e; p++)
		(*p)();
	return 0;
}
core_initcall(run_host_initcalls);
