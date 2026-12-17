/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Waitsets on Windows: not supported (spec/state-channel.md §9.8). open
 * returns NOTSUP, so no other call can be given a set.
 */
#include <psmsgr/waitset.h>

#include "internal.h"

#include <stddef.h>

bool psmi_test_waitv_enosys;

int psmsgr_waitset_open(psmsgr_waitset **out)
{
    if (out == NULL)
        return PSMSGR_E_INVAL;
    *out = NULL;
    return PSMSGR_E_NOTSUP;
}

void psmsgr_waitset_close(psmsgr_waitset *ws)
{
    (void)ws;
}

int psmsgr_waitset_add(psmsgr_waitset *ws, psmsgr_state_reader *r, uint32_t last_generation,
                       uint64_t token)
{
    (void)ws;
    (void)r;
    (void)last_generation;
    (void)token;
    return PSMSGR_E_INVAL;
}

int psmsgr_waitset_remove(psmsgr_waitset *ws, psmsgr_state_reader *r)
{
    (void)ws;
    (void)r;
    return PSMSGR_E_INVAL;
}

void psmsgr_waitset_wake(psmsgr_waitset *ws)
{
    (void)ws;
}

int psmsgr_waitset_wait(psmsgr_waitset *ws, int32_t timeout_ms, psmsgr_waitset_event *events,
                        uint32_t cap, uint32_t *n)
{
    (void)ws;
    (void)timeout_ms;
    (void)events;
    (void)cap;
    if (n != NULL)
        *n = 0;
    return PSMSGR_E_INVAL;
}
