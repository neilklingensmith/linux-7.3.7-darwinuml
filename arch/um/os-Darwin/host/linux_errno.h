/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host compat for UML on macOS: host code sees errno and the E* names in
 * Linux numbering, so the -errno values it hands the kernel are Linux ones.
 * errno itself is translated by __um_errno() (host/errno.c).
 */
#ifndef _UM_DARWIN_LINUX_ERRNO_H
#define _UM_DARWIN_LINUX_ERRNO_H
#include <errno.h>
#undef E2BIG
#define E2BIG 7
#undef EACCES
#define EACCES 13
#undef EADDRINUSE
#define EADDRINUSE 98
#undef EADDRNOTAVAIL
#define EADDRNOTAVAIL 99
#undef EADV
#define EADV 68
#undef EAFNOSUPPORT
#define EAFNOSUPPORT 97
#undef EAGAIN
#define EAGAIN 11
#undef EALREADY
#define EALREADY 114
#undef EAUTH
#define EAUTH 13
#undef EBADARCH
#define EBADARCH 8
#undef EBADE
#define EBADE 52
#undef EBADEXEC
#define EBADEXEC 8
#undef EBADF
#define EBADF 9
#undef EBADFD
#define EBADFD 77
#undef EBADMACHO
#define EBADMACHO 8
#undef EBADMSG
#define EBADMSG 74
#undef EBADR
#define EBADR 53
#undef EBADRPC
#define EBADRPC 5
#undef EBADRQC
#define EBADRQC 56
#undef EBADSLT
#define EBADSLT 57
#undef EBFONT
#define EBFONT 59
#undef EBUSY
#define EBUSY 16
#undef ECANCELED
#define ECANCELED 125
#undef ECHILD
#define ECHILD 10
#undef ECHRNG
#define ECHRNG 44
#undef ECOMM
#define ECOMM 70
#undef ECONNABORTED
#define ECONNABORTED 103
#undef ECONNREFUSED
#define ECONNREFUSED 111
#undef ECONNRESET
#define ECONNRESET 104
#undef EDEADLK
#define EDEADLK 35
#undef EDESTADDRREQ
#define EDESTADDRREQ 89
#undef EDEVERR
#define EDEVERR 5
#undef EDOM
#define EDOM 33
#undef EDOTDOT
#define EDOTDOT 73
#undef EDQUOT
#define EDQUOT 122
#undef EEXIST
#define EEXIST 17
#undef EFAULT
#define EFAULT 14
#undef EFBIG
#define EFBIG 27
#undef EFTYPE
#define EFTYPE 134
#undef EHOSTDOWN
#define EHOSTDOWN 112
#undef EHOSTUNREACH
#define EHOSTUNREACH 113
#undef EHWPOISON
#define EHWPOISON 133
#undef EIDRM
#define EIDRM 43
#undef EILSEQ
#define EILSEQ 84
#undef EINPROGRESS
#define EINPROGRESS 115
#undef EINTR
#define EINTR 4
#undef EINVAL
#define EINVAL 22
#undef EIO
#define EIO 5
#undef EISCONN
#define EISCONN 106
#undef EISDIR
#define EISDIR 21
#undef EISNAM
#define EISNAM 120
#undef EKEYEXPIRED
#define EKEYEXPIRED 127
#undef EKEYREJECTED
#define EKEYREJECTED 129
#undef EKEYREVOKED
#define EKEYREVOKED 128
#undef EL2HLT
#define EL2HLT 51
#undef EL2NSYNC
#define EL2NSYNC 45
#undef EL3HLT
#define EL3HLT 46
#undef EL3RST
#define EL3RST 47
#undef ELIBACC
#define ELIBACC 79
#undef ELIBBAD
#define ELIBBAD 80
#undef ELIBEXEC
#define ELIBEXEC 83
#undef ELIBMAX
#define ELIBMAX 82
#undef ELIBSCN
#define ELIBSCN 81
#undef ELNRNG
#define ELNRNG 48
#undef ELOOP
#define ELOOP 40
#undef EMEDIUMTYPE
#define EMEDIUMTYPE 124
#undef EMFILE
#define EMFILE 24
#undef EMLINK
#define EMLINK 31
#undef EMSGSIZE
#define EMSGSIZE 90
#undef EMULTIHOP
#define EMULTIHOP 72
#undef ENAMETOOLONG
#define ENAMETOOLONG 36
#undef ENAVAIL
#define ENAVAIL 119
#undef ENEEDAUTH
#define ENEEDAUTH 13
#undef ENETDOWN
#define ENETDOWN 100
#undef ENETRESET
#define ENETRESET 102
#undef ENETUNREACH
#define ENETUNREACH 101
#undef ENFILE
#define ENFILE 23
#undef ENOANO
#define ENOANO 55
#undef ENOATTR
#define ENOATTR 61
#undef ENOBUFS
#define ENOBUFS 105
#undef ENOCSI
#define ENOCSI 50
#undef ENODATA
#define ENODATA 61
#undef ENODEV
#define ENODEV 19
#undef ENOENT
#define ENOENT 2
#undef ENOEXEC
#define ENOEXEC 8
#undef ENOKEY
#define ENOKEY 126
#undef ENOLCK
#define ENOLCK 37
#undef ENOLINK
#define ENOLINK 67
#undef ENOMEDIUM
#define ENOMEDIUM 123
#undef ENOMEM
#define ENOMEM 12
#undef ENOMSG
#define ENOMSG 42
#undef ENONET
#define ENONET 64
#undef ENOPKG
#define ENOPKG 65
#undef ENOPOLICY
#define ENOPOLICY 1
#undef ENOPROTOOPT
#define ENOPROTOOPT 92
#undef ENOSPC
#define ENOSPC 28
#undef ENOSR
#define ENOSR 63
#undef ENOSTR
#define ENOSTR 60
#undef ENOSYS
#define ENOSYS 38
#undef ENOTBLK
#define ENOTBLK 15
#undef ENOTCAPABLE
#define ENOTCAPABLE 1
#undef ENOTCONN
#define ENOTCONN 107
#undef ENOTDIR
#define ENOTDIR 20
#undef ENOTEMPTY
#define ENOTEMPTY 39
#undef ENOTNAM
#define ENOTNAM 118
#undef ENOTRECOVERABLE
#define ENOTRECOVERABLE 131
#undef ENOTSOCK
#define ENOTSOCK 88
#undef ENOTSUP
#define ENOTSUP 95
#undef ENOTTY
#define ENOTTY 25
#undef ENOTUNIQ
#define ENOTUNIQ 76
#undef ENXIO
#define ENXIO 6
#undef EOPNOTSUPP
#define EOPNOTSUPP 95
#undef EOVERFLOW
#define EOVERFLOW 75
#undef EOWNERDEAD
#define EOWNERDEAD 130
#undef EPERM
#define EPERM 1
#undef EPFNOSUPPORT
#define EPFNOSUPPORT 96
#undef EPIPE
#define EPIPE 32
#undef EPROCLIM
#define EPROCLIM 11
#undef EPROCUNAVAIL
#define EPROCUNAVAIL 5
#undef EPROGMISMATCH
#define EPROGMISMATCH 5
#undef EPROGUNAVAIL
#define EPROGUNAVAIL 5
#undef EPROTO
#define EPROTO 71
#undef EPROTONOSUPPORT
#define EPROTONOSUPPORT 93
#undef EPROTOTYPE
#define EPROTOTYPE 91
#undef EPWROFF
#define EPWROFF 5
#undef EQFULL
#define EQFULL 105
#undef ERANGE
#define ERANGE 34
#undef EREMCHG
#define EREMCHG 78
#undef EREMOTE
#define EREMOTE 66
#undef EREMOTEIO
#define EREMOTEIO 121
#undef ERESTART
#define ERESTART 85
#undef ERFKILL
#define ERFKILL 132
#undef EROFS
#define EROFS 30
#undef ERPCMISMATCH
#define ERPCMISMATCH 5
#undef ESHLIBVERS
#define ESHLIBVERS 8
#undef ESHUTDOWN
#define ESHUTDOWN 108
#undef ESOCKTNOSUPPORT
#define ESOCKTNOSUPPORT 94
#undef ESPIPE
#define ESPIPE 29
#undef ESRCH
#define ESRCH 3
#undef ESRMNT
#define ESRMNT 69
#undef ESTALE
#define ESTALE 116
#undef ESTRPIPE
#define ESTRPIPE 86
#undef ETIME
#define ETIME 62
#undef ETIMEDOUT
#define ETIMEDOUT 110
#undef ETOOMANYREFS
#define ETOOMANYREFS 109
#undef ETXTBSY
#define ETXTBSY 26
#undef EUCLEAN
#define EUCLEAN 117
#undef EUNATCH
#define EUNATCH 49
#undef EUSERS
#define EUSERS 87
#undef EXDEV
#define EXDEV 18
#undef EXFULL
#define EXFULL 54
extern int *__um_errno(void);
#undef errno
#define errno (*__um_errno())
#endif
