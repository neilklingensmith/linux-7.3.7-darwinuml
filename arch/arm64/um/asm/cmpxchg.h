/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_CMPXCHG_H
#define __UM_ARM64_CMPXCHG_H

#define __um_xchg(ptr, x, mo)	__atomic_exchange_n((ptr), (x), (mo))

#define __um_cmpxchg(ptr, o, n, mo) ({					\
	__typeof__(*(ptr)) __old = (o);					\
	__atomic_compare_exchange_n((ptr), &__old, (n), false, (mo), __ATOMIC_RELAXED); \
	__old;								\
})

#define arch_xchg(ptr, x)		__um_xchg(ptr, x, __ATOMIC_SEQ_CST)
#define arch_xchg_relaxed(ptr, x)	__um_xchg(ptr, x, __ATOMIC_RELAXED)
#define arch_cmpxchg(ptr, o, n)		__um_cmpxchg(ptr, o, n, __ATOMIC_SEQ_CST)
#define arch_cmpxchg_relaxed(ptr, o, n)	__um_cmpxchg(ptr, o, n, __ATOMIC_RELAXED)
#define arch_cmpxchg64(ptr, o, n)	arch_cmpxchg(ptr, o, n)
#define arch_cmpxchg64_relaxed(ptr, o, n) arch_cmpxchg_relaxed(ptr, o, n)
#define arch_cmpxchg_local(ptr, o, n)	arch_cmpxchg_relaxed(ptr, o, n)
#define arch_cmpxchg64_local(ptr, o, n)	arch_cmpxchg_relaxed(ptr, o, n)

/* 128-bit cmpxchg is not provided (system_has_cmpxchg128() is false) */

#endif
