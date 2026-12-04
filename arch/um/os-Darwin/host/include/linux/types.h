/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host compat for UML on macOS: what <linux/types.h> means to a host
 * program (the uapi fixed-width types), not the kernel's version.
 */
#ifndef _UM_DARWIN_LINUX_TYPES_H
#define _UM_DARWIN_LINUX_TYPES_H
#include <asm/types.h>
typedef __u16 __le16;
typedef __u16 __be16;
typedef __u32 __le32;
typedef __u32 __be32;
typedef __u64 __le64;
typedef __u64 __be64;
typedef __u16 __sum16;
typedef __u32 __wsum;
typedef __u64 __attribute__((aligned(8))) __aligned_u64;
#endif
