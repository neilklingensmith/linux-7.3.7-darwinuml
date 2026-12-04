// SPDX-License-Identifier: GPL-2.0
/*
 * Host half of the macOS host interface: the calls the kernel makes into
 * the host that are not part of the usual os_* layer, and shims for the
 * kernel's variadic functions.
 *
 * Darwin arm64 passes variadic arguments on the stack, AAPCS64 (vmlinux)
 * in registers, so neither side may call the other's variadic functions.
 * Host code calling printk() or panic() lands in the shims below, which
 * format the message here and hand the kernel a plain "%s".
 */
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <init.h>
#include <os.h>

/* The kernel's own printk and panic (see genglue.py: __kernel_ prefix) */
extern int __kernel__printk(const char *fmt, const char *s);
extern void __kernel_panic(const char *fmt, const char *s)
	__attribute__((noreturn));

int _printk(const char *fmt, ...)
{
	char buf[1024];
	va_list args;

	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	return __kernel__printk("%s", buf);
}

void panic(const char *fmt, ...)
{
	char buf[1024];
	va_list args;

	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	__kernel_panic("%s", buf);
}

void os_info_str(const char *s)
{
	os_info("%s", s);
}

void os_warn_str(const char *s)
{
	os_warn("%s", s);
}

void os_write_stdout(const char *s)
{
	fputs(s, stdout);
	fflush(stdout);
}

/* The UML tables host objects put in Mach-O sections (see init.h) */
void uml_host_table(int which, void **start, void **end)
{
	static const char * const sect[] = {
		[UML_HOST_TAB_SETUP]		= "__umlsetup",
		[UML_HOST_TAB_HELP]		= "__umlhelp",
		[UML_HOST_TAB_POSTSETUP]	= "__umlpost",
		[UML_HOST_TAB_EXITCALL]		= "__umlexit",
		[UML_HOST_TAB_INITCALL]		= "__umlinit",
	};
	unsigned long size = 0;
	char *p = NULL;

	if (which >= 0 && which < (int)(sizeof(sect) / sizeof(sect[0])))
		p = (char *) getsectiondata(&_mh_execute_header, "__DATA",
					    sect[which], &size);
	if (!p)
		size = 0;
	*start = p;
	*end = p + size;
}

/*
 * The kernel's "brk": UML treats the memory between the end of its image
 * and the brk as reserved.  The loader sets it to the end of vmlinux.
 */
unsigned long uml_brk;

void *uml_sbrk(long incr)
{
	unsigned long old = uml_brk;

	uml_brk += incr;
	return (void *) old;
}

/* Like vsnprintf(), but returns what was written (kernel semantics) */
int vscnprintf(char *buf, size_t size, const char *fmt, va_list args)
{
	int n;

	if (!size)
		return 0;
	n = vsnprintf(buf, size, fmt, args);
	if (n < 0)
		return 0;
	return (size_t)n >= size ? (int)size - 1 : n;
}
