/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Output timeline diagnostics. A discontinuity is reported, never concealed
 * by writing late samples into an earlier slot. No locks or logging in IO. */
#ifndef NT01_HAL_CADENCE_H
#define NT01_HAL_CADENCE_H
#include <stdatomic.h>
#include <math.h>
#include <stdint.h>
#include "Nt01HalTiming.h"

_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "audio counters must be lock free");
typedef struct {
    _Atomic uint64_t calls, frames, other_size, invalid, first_host, last_host;
    _Atomic uint64_t expected_start, gaps, gap_frames, overlaps;
} Nt01HalCadence;

static inline void nt01_cadence_reset(Nt01HalCadence *c)
{
#define CLEAR(x) atomic_store_explicit(&c->x, 0, memory_order_relaxed)
    CLEAR(calls); CLEAR(frames); CLEAR(other_size); CLEAR(invalid);
    CLEAR(first_host); CLEAR(last_host); CLEAR(expected_start);
    CLEAR(gaps); CLEAR(gap_frames); CLEAR(overlaps);
#undef CLEAR
}

static inline void nt01_cadence_note(Nt01HalCadence *c, uint64_t now,
                                     uint32_t n, int valid, double sample)
{
    /* Only selected output operations reach here. Differences reflect the
     * ordering seen by this device, not per-application attribution. */
    if (!atomic_fetch_add_explicit(&c->calls, 1, memory_order_relaxed))
        atomic_store_explicit(&c->first_host, now, memory_order_relaxed);
    atomic_store_explicit(&c->last_host, now, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->frames, n, memory_order_relaxed);
    if (n != NT01_HAL_STAMP_FRAMES)
        atomic_fetch_add_explicit(&c->other_size, 1, memory_order_relaxed);
    if (!n || !valid || !isfinite(sample) || sample < 0.0 ||
        sample >= 9007199254740992.0 || (double)(uint64_t)sample != sample) {
        atomic_fetch_add_explicit(&c->invalid, 1, memory_order_relaxed);
        atomic_store_explicit(&c->expected_start, 0, memory_order_relaxed);
        return;
    }
    const uint64_t at = (uint64_t)sample;
    const uint64_t next = atomic_exchange_explicit(&c->expected_start, at+n, memory_order_relaxed);
    if (!next) return;
    if (at > next) {
        atomic_fetch_add_explicit(&c->gaps, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&c->gap_frames, at-next, memory_order_relaxed);
    } else if (at < next) {
        atomic_fetch_add_explicit(&c->overlaps, 1, memory_order_relaxed);
    }
}
#endif