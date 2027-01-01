/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifdef NDEBUG
#error "Timing tests require active assertions"
#endif
#include <assert.h>
#include <stdio.h>
#include "Nt01HalTiming.h"
#include "Nt01HalCadence.h"

int main(void)
{
    const uint64_t a = 25000000u, hz = 24000000u;
    for (uint64_t i = 0; i < 640u; ++i) {
        const uint64_t sample = i * NT01_HAL_STAMP_FRAMES;
        const uint64_t tick = a + sample * (hz / NT01_AUDIO_RATE);
        Nt01HalStamp s = nt01_hal_stamp(a, tick, hz);
        assert(s.frame == sample && s.ticks == tick);
        s = nt01_hal_stamp(a, tick + NT01_HAL_STAMP_FRAMES * (hz / NT01_AUDIO_RATE) - 1u, hz);
        assert(s.frame == sample && s.ticks == tick);
    }
    Nt01HalStamp s = nt01_hal_stamp(a, a - 1u, hz);
    assert(s.frame == 0u && s.ticks == a);
    s = nt01_hal_stamp(0u, UINT64_MAX, UINT64_MAX);
    assert(s.frame == (48000u / NT01_HAL_STAMP_FRAMES) * NT01_HAL_STAMP_FRAMES && s.ticks <= UINT64_MAX);
    assert(nt01_hal_scale(UINT64_MAX, UINT64_MAX, 1u) == UINT64_MAX);

    /* Callback can be late vs wall time and still ahead of the DMA consumer. */
    Nt01HalSpan x = nt01_hal_span(3400, 2000, 192, 1, 2600.0, 0, 0);
    assert(x.frame == 2600u && x.count == 192u && !x.skip && !x.clock_fallback);
    x = nt01_hal_span(3400, 2600, 192, 1, 2510.0, 0, 0);
    assert(x.frame == 2600u && x.count == 102u && x.skip == 90u && !x.clock_fallback);
    x = nt01_hal_span(3400, 2600, 192, 1, 1400.0, 0, 0);
    assert(!x.count && x.skip == 192u && !x.clock_fallback);
    x = nt01_hal_span(3400, 2000, 192, 1, NAN, 1, 3150u);
    assert(x.frame == 3150u && x.count == 192u && x.clock_fallback);
    x = nt01_hal_span(3400, 2000, 192, 1, INFINITY, 1, 90000u);
    assert(x.frame == 3400u && x.count == 192u && x.clock_fallback);
    x = nt01_hal_span(3400, 2000, 192, 1, -123.0, 0, 0);
    assert(x.frame == 3400u && x.count == 192u && x.clock_fallback);
    x = nt01_hal_span(3400, 2000, 192, 1, 34758.0, 0, 0);
    assert(x.frame == 34758u && x.count == 10u);
    assert(!nt01_hal_span(3400, 2000, 192, 1, 34900.0, 0, 0).count);
    assert(!nt01_hal_span(3400, 2000, 4097, 0, 0.0, 0, 0).count);
    assert(!nt01_hal_span(UINT64_MAX, 2000, 192, 0, 0.0, 0, 0).count);
    assert(nt01_hal_read_floor(100, 100000u) == 0u);
    assert(nt01_hal_read_floor(3200, 1400u) == 1400u);
    assert(nt01_hal_read_floor(3200, 3600u) == 3600u);
    assert(nt01_hal_stamp(a, a+95999, hz).frame == 0);
    assert(nt01_hal_stamp(a, a+96000, hz).frame == 192);
    /* A 192-frame buffer with labels advancing by 260/264 produces
     * 68/72 unfilled frames respectively. Never hide them by packing PCM. */
    Nt01HalCadence c = {0};
    nt01_cadence_note(&c, 1000, 192, 1, 808);
    nt01_cadence_note(&c, 131000, 192, 1, 1068);
    nt01_cadence_note(&c, 263000, 192, 1, 1332);
    assert(c.calls==3 && c.frames==576 && c.gaps==2 && c.gap_frames==140);
    assert(c.first_host==1000 && c.last_host==263000 && c.other_size==0);
    nt01_cadence_note(&c, 264000, 192, 1, 1332);
    assert(c.overlaps==1);
    nt01_cadence_note(&c, 266000, 256, 0, 1800);
    nt01_cadence_note(&c, 267000, 192, 1, NAN);
    nt01_cadence_note(&c, 268000, 192, 1, -1);
    nt01_cadence_note(&c, 269000, 192, 1, 1950.125);
    nt01_cadence_note(&c, 270000, 192, 1, 9000);
    assert(c.invalid==4 && c.other_size==1 && c.gap_frames==140);
    nt01_cadence_reset(&c);
    for (unsigned i=0; i<2400; ++i) {
        const uint64_t now=a+96000ull*i+((i*7919u)%90000u);
        Nt01HalStamp q=nt01_hal_stamp(a,now,hz);
        assert(q.frame==192ull*i && q.ticks==a+96000ull*i);
        nt01_cadence_note(&c, now, 192, 1, (double)q.frame);
    }
    assert(c.calls==2400 && c.frames==460800 && !c.gaps && !c.gap_frames &&
           !c.invalid && !c.overlaps && !c.other_size);
    puts("NT01 HAL 4ms clock, cadence and ring regression: PASS");
    return 0;
}
