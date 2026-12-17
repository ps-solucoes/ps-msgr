/* SPDX-License-Identifier: Apache-2.0 */
/* The futex syscall, private to the Linux sources (os_linux.c, waitset.c). */
#ifndef PSMSGR_FUTEX_H
#define PSMSGR_FUTEX_H

#include <sys/syscall.h>

/* 32-bit arches have a separate futex syscall taking the 64-bit
 * struct __kernel_timespec; 64-bit arches only have the one. */
#ifdef SYS_futex_time64
#define PSMI_SYS_FUTEX SYS_futex_time64
#else
#define PSMI_SYS_FUTEX SYS_futex
#endif

#endif /* PSMSGR_FUTEX_H */
