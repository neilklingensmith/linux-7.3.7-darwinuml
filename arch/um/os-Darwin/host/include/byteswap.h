/* SPDX-License-Identifier: GPL-2.0 */
/* glibc <byteswap.h> for the macOS host build */
#ifndef _UM_DARWIN_BYTESWAP_H
#define _UM_DARWIN_BYTESWAP_H
#define bswap_16(x) __builtin_bswap16(x)
#define bswap_32(x) __builtin_bswap32(x)
#define bswap_64(x) __builtin_bswap64(x)
#endif
