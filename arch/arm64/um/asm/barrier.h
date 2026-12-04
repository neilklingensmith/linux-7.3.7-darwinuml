/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __UM_ARM64_BARRIER_H
#define __UM_ARM64_BARRIER_H
#define mb()		__asm__ __volatile__("dmb ish" ::: "memory")
#define rmb()		__asm__ __volatile__("dmb ishld" ::: "memory")
#define wmb()		__asm__ __volatile__("dmb ishst" ::: "memory")
#define dma_rmb()	rmb()
#define dma_wmb()	wmb()
#include <asm-generic/barrier.h>
#endif
