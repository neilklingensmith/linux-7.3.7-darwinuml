/* SPDX-License-Identifier: GPL-2.0 */
/* Host compat for UML on macOS: the attribute macros host code uses. */
#ifndef _UM_DARWIN_COMPILER_TYPES_H
#define _UM_DARWIN_COMPILER_TYPES_H
#ifndef __used
#define __used			__attribute__((__used__))
#endif
#define __aligned(x)		__attribute__((__aligned__(x)))
#define __packed		__attribute__((__packed__))
#define __always_inline		inline __attribute__((__always_inline__))
#define __noreturn		__attribute__((__noreturn__))
#define __weak			__attribute__((__weak__))
#define __maybe_unused		__attribute__((__unused__))
#define noinline		__attribute__((__noinline__))
#endif
#ifndef __acquires
#define __acquires(x)
#define __releases(x)
#define __must_hold(x)
#endif
