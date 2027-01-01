/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Playback-clock and ring coordinates shared with the host regression. */
#ifndef NT01_HAL_TIMING_H
#define NT01_HAL_TIMING_H
#include <math.h>
#include <stdint.h>
#include "Nt01AudioAbi.h"

/* The NT01 device delivers 192 frames per 4 ms callback. Advertise the
 * same fixed clock period that GetZeroTimeStamp actually quantizes to.
 * Do not mutate the kernel ABI, DMA period, or the read-floor guard. */
#define NT01_HAL_STAMP_FRAMES 192u
_Static_assert(NT01_AUDIO_RATE == 250u * NT01_HAL_STAMP_FRAMES, "4 ms HAL clock");

typedef struct { uint64_t frame, ticks; } Nt01HalStamp;
typedef struct { uint64_t frame; uint32_t skip, count; uint8_t clock_fallback; } Nt01HalSpan;

static inline uint64_t nt01_hal_scale(uint64_t n, uint64_t mul, uint64_t div)
{
    if (!div) return 0;
    const __uint128_t v = (__uint128_t)n * mul / div;
    return v > UINT64_MAX ? UINT64_MAX : (uint64_t)v;
}

static inline uint64_t nt01_hal_elapsed(uint64_t origin, uint64_t time, uint64_t hz)
{
    return time > origin ? nt01_hal_scale(time - origin, NT01_AUDIO_RATE, hz) : 0;
}

static inline Nt01HalStamp nt01_hal_stamp(uint64_t origin, uint64_t now, uint64_t hz)
{
    const uint64_t elapsed = nt01_hal_elapsed(origin, now, hz);
    const uint64_t sample = elapsed - elapsed % NT01_HAL_STAMP_FRAMES;
    /* Use the host tick of this sample boundary, not the query's host tick. */
    const uint64_t ticks = nt01_hal_scale(sample, hz, NT01_AUDIO_RATE);
    return (Nt01HalStamp){ sample, ticks > UINT64_MAX - origin ? UINT64_MAX : origin + ticks };
}

/* StartOutput can publish a new anchor before the idle worker resets its
 * old consumer cursor. A consumer many periods ahead of the new device
 * clock cannot belong to the new cycle. Wait for its new coordinates. */
static inline uint64_t nt01_hal_read_floor(uint64_t elapsed, uint64_t cursor)
{
    const uint64_t guard = NT01_AUDIO_LATENCY_FRAMES + NT01_AUDIO_ZTS_PERIOD_FRAMES;
    return cursor > elapsed && cursor - elapsed > guard ? 0u : cursor;
}

static inline Nt01HalSpan nt01_hal_span(uint64_t elapsed, uint64_t read, uint32_t frames,
                                        int valid_sample, double sample,
                                        int valid_host, uint64_t host_frame)
{
    const uint64_t window = NT01_AUDIO_RING_FRAMES / 2u;
    Nt01HalSpan s = { 0 };
    if (!frames || frames > 4096u || read > UINT64_MAX - window || elapsed > UINT64_MAX - window)
        return s;
    const uint64_t low = elapsed > window ? elapsed - window : 0;
    const uint64_t high = elapsed + window;
    uint64_t at = 0;
    if (valid_sample && isfinite(sample) && sample >= 0.0 && sample < 9007199254740992.0) {
        at = (uint64_t)sample;
        if (at >= low && at <= high) goto resolve;
        /* An unexpectedly distant device-clock label is not a ring index. */
    }
    s.clock_fallback = 1u;
    at = valid_host && host_frame >= low && host_frame <= high ? host_frame : elapsed;
resolve:
    if (at < read) {
        const uint64_t lost = read - at;
        if (lost >= frames) { s.skip = frames; return s; }
        s.skip = (uint32_t)lost;
        at = read;
    }
    const uint64_t limit = read + window;
    if (at >= limit) return s;
    const uint32_t remaining = frames - s.skip;
    const uint64_t space = limit - at;
    s.frame = at;
    s.count = space < remaining ? (uint32_t)space : remaining;
    return s;
}
#endif
