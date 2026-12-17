/* SPDX-License-Identifier: Apache-2.0 */
/* The Linux types and inline functions of the OS layer (os.h). */
#ifndef PSMSGR_OS_LINUX_H
#define PSMSGR_OS_LINUX_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

typedef char psmi_char;

typedef struct {
    int fd;
} psmi_file;

typedef struct {
    uint64_t dev, ino;
} psmi_identity;

typedef struct {
    char unused; /* futex wakes need nothing kept */
} psmi_waker;

static inline uint64_t psmi_clock_ns_(clockid_t clock)
{
    struct timespec ts;
    /* Cannot fail for the clocks used here with a valid pointer. */
    (void)clock_gettime(clock, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static inline uint64_t psmi_mono_ns(void)
{
    return psmi_clock_ns_(CLOCK_MONOTONIC);
}

static inline uint64_t psmi_real_ns(void)
{
    return psmi_clock_ns_(CLOCK_REALTIME);
}

static inline bool psmi_identity_equal(const psmi_identity *a, const psmi_identity *b)
{
    return a->dev == b->dev && a->ino == b->ino;
}

#endif /* PSMSGR_OS_LINUX_H */
