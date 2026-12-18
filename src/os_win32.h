/* SPDX-License-Identifier: Apache-2.0 */
/* The Windows types and inline functions of the OS layer (os.h). */
#ifndef PSMSGR_OS_WIN32_H
#define PSMSGR_OS_WIN32_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

#include <windows.h>

typedef wchar_t psmi_char;

typedef struct {
    HANDLE h;
} psmi_file;

/* §9.1: the volume serial number and the 128-bit file ID (FILE_ID_INFO). */
typedef struct {
    uint64_t volume;
    uint8_t file[16];
} psmi_identity;

/* Length of an event name without its "Global\" prefix (§9.5):
 * psmsgr.<16 hex>.<32 hex>.<8 hex> */
#define PSMI_EVENT_NAME_LEN 65

/* §9.5: an event's name for file `id` and notify value n, without the
 * "Global\" prefix and not terminated: PSMI_EVENT_NAME_LEN characters. */
void psmi_event_name(wchar_t *out, const psmi_identity *id, uint32_t n);

/* §9.5: the writer's handle to \BaseNamedObjects, and its events' names
 * with the notify value left to fill in. */
typedef struct {
    HANDLE dir;
    wchar_t name[PSMI_EVENT_NAME_LEN];
} psmi_waker;

/* §9.6: QueryUnbiasedInterruptTimePrecise, in 100 ns units. */
static inline uint64_t psmi_mono_ns(void)
{
    ULONGLONG t;
    QueryUnbiasedInterruptTimePrecise(&t);
    return (uint64_t)t * 100u;
}

/* §9.6: GetSystemTimePreciseAsFileTime, from 1601 to the Unix epoch. */
static inline uint64_t psmi_real_ns(void)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t = (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
    return (t - UINT64_C(116444736000000000)) * 100u;
}

static inline bool psmi_identity_equal(const psmi_identity *a, const psmi_identity *b)
{
    return a->volume == b->volume && memcmp(a->file, b->file, sizeof a->file) == 0;
}

#endif /* PSMSGR_OS_WIN32_H */
