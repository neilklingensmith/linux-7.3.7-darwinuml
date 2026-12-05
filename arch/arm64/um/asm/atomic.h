/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Atomics for UML on arm64, from the compiler's __atomic builtins (inline
 * LSE code: vmlinux is built with -march=armv8.1-a -mno-outline-atomics).
 * Only the fully ordered and relaxed forms are provided; the generic
 * fallbacks build the rest.
 */
#ifndef __UM_ARM64_ATOMIC_H
#define __UM_ARM64_ATOMIC_H

#include <linux/types.h>
#include <asm/cmpxchg.h>
#include <asm/barrier.h>

#define ATOMIC64_INIT(i)	{ (i) }

#define arch_atomic_read(v)		READ_ONCE((v)->counter)
#define arch_atomic_set(v, i)		WRITE_ONCE((v)->counter, (i))
#define arch_atomic64_read(v)		READ_ONCE((v)->counter)
#define arch_atomic64_set(v, i)		WRITE_ONCE((v)->counter, (i))

#define UM_ATOMIC_OP(op, fop, type, pfx, ctype)				\
static __always_inline void arch_##pfx##_##op(ctype i, type *v)	\
{									\
	__atomic_##fop(&v->counter, i, __ATOMIC_RELAXED);		\
}									\
static __always_inline ctype arch_##pfx##_fetch_##op(ctype i, type *v)	\
{									\
	return __atomic_##fop(&v->counter, i, __ATOMIC_SEQ_CST);	\
}									\
static __always_inline ctype arch_##pfx##_fetch_##op##_relaxed(ctype i, type *v) \
{									\
	return __atomic_##fop(&v->counter, i, __ATOMIC_RELAXED);	\
}
#define arch_atomic_fetch_add arch_atomic_fetch_add
#define arch_atomic_fetch_add_relaxed arch_atomic_fetch_add_relaxed
#define arch_atomic_fetch_sub arch_atomic_fetch_sub
#define arch_atomic_fetch_sub_relaxed arch_atomic_fetch_sub_relaxed
#define arch_atomic_fetch_and arch_atomic_fetch_and
#define arch_atomic_fetch_and_relaxed arch_atomic_fetch_and_relaxed
#define arch_atomic_fetch_or arch_atomic_fetch_or
#define arch_atomic_fetch_or_relaxed arch_atomic_fetch_or_relaxed
#define arch_atomic_fetch_xor arch_atomic_fetch_xor
#define arch_atomic_fetch_xor_relaxed arch_atomic_fetch_xor_relaxed
#define arch_atomic64_fetch_add arch_atomic64_fetch_add
#define arch_atomic64_fetch_add_relaxed arch_atomic64_fetch_add_relaxed
#define arch_atomic64_fetch_sub arch_atomic64_fetch_sub
#define arch_atomic64_fetch_sub_relaxed arch_atomic64_fetch_sub_relaxed
#define arch_atomic64_fetch_and arch_atomic64_fetch_and
#define arch_atomic64_fetch_and_relaxed arch_atomic64_fetch_and_relaxed
#define arch_atomic64_fetch_or arch_atomic64_fetch_or
#define arch_atomic64_fetch_or_relaxed arch_atomic64_fetch_or_relaxed
#define arch_atomic64_fetch_xor arch_atomic64_fetch_xor
#define arch_atomic64_fetch_xor_relaxed arch_atomic64_fetch_xor_relaxed

UM_ATOMIC_OP(add, fetch_add, atomic_t, atomic, int)
UM_ATOMIC_OP(sub, fetch_sub, atomic_t, atomic, int)
UM_ATOMIC_OP(and, fetch_and, atomic_t, atomic, int)
UM_ATOMIC_OP(or,  fetch_or,  atomic_t, atomic, int)
UM_ATOMIC_OP(xor, fetch_xor, atomic_t, atomic, int)
UM_ATOMIC_OP(add, fetch_add, atomic64_t, atomic64, s64)
UM_ATOMIC_OP(sub, fetch_sub, atomic64_t, atomic64, s64)
UM_ATOMIC_OP(and, fetch_and, atomic64_t, atomic64, s64)
UM_ATOMIC_OP(or,  fetch_or,  atomic64_t, atomic64, s64)
UM_ATOMIC_OP(xor, fetch_xor, atomic64_t, atomic64, s64)
#undef UM_ATOMIC_OP

#define UM_ATOMIC_RET(op, fop, type, pfx, ctype)			\
static __always_inline ctype arch_##pfx##_##op##_return(ctype i, type *v) \
{									\
	return __atomic_##fop(&v->counter, i, __ATOMIC_SEQ_CST);	\
}									\
static __always_inline ctype arch_##pfx##_##op##_return_relaxed(ctype i, type *v) \
{									\
	return __atomic_##fop(&v->counter, i, __ATOMIC_RELAXED);	\
}
UM_ATOMIC_RET(add, add_fetch, atomic_t, atomic, int)
UM_ATOMIC_RET(sub, sub_fetch, atomic_t, atomic, int)
UM_ATOMIC_RET(add, add_fetch, atomic64_t, atomic64, s64)
UM_ATOMIC_RET(sub, sub_fetch, atomic64_t, atomic64, s64)
#undef UM_ATOMIC_RET
#define arch_atomic_add_return arch_atomic_add_return
#define arch_atomic_add_return_relaxed arch_atomic_add_return_relaxed
#define arch_atomic_sub_return arch_atomic_sub_return
#define arch_atomic_sub_return_relaxed arch_atomic_sub_return_relaxed
#define arch_atomic64_add_return arch_atomic64_add_return
#define arch_atomic64_add_return_relaxed arch_atomic64_add_return_relaxed
#define arch_atomic64_sub_return arch_atomic64_sub_return
#define arch_atomic64_sub_return_relaxed arch_atomic64_sub_return_relaxed

#define arch_atomic_add arch_atomic_add
#define arch_atomic_sub arch_atomic_sub
#define arch_atomic_and arch_atomic_and
#define arch_atomic_or arch_atomic_or
#define arch_atomic_xor arch_atomic_xor
#define arch_atomic64_add arch_atomic64_add
#define arch_atomic64_sub arch_atomic64_sub
#define arch_atomic64_and arch_atomic64_and
#define arch_atomic64_or arch_atomic64_or
#define arch_atomic64_xor arch_atomic64_xor

#define arch_atomic_xchg(v, n)			arch_xchg(&(v)->counter, n)
#define arch_atomic_xchg_relaxed(v, n)		arch_xchg_relaxed(&(v)->counter, n)
#define arch_atomic_cmpxchg(v, o, n)		arch_cmpxchg(&(v)->counter, o, n)
#define arch_atomic_cmpxchg_relaxed(v, o, n)	arch_cmpxchg_relaxed(&(v)->counter, o, n)
#define arch_atomic64_xchg(v, n)		arch_xchg(&(v)->counter, n)
#define arch_atomic64_xchg_relaxed(v, n)	arch_xchg_relaxed(&(v)->counter, n)
#define arch_atomic64_cmpxchg(v, o, n)		arch_cmpxchg(&(v)->counter, o, n)
#define arch_atomic64_cmpxchg_relaxed(v, o, n)	arch_cmpxchg_relaxed(&(v)->counter, o, n)

#endif
