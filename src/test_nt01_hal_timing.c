/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifdef NDEBUG
#error "Timing tests require active assertions"
#endif
#include <assert.h>
#include <stdio.h>
#include "Nt01HalTiming.h"

int main(void)
{
    const uint64_t a = 25000000u, hz = 24000000u;
    for (uint64_t i = 0; i < 640u; ++i) {
        const uint64_t sample = i * NT01_AUDIO_ZTS_PERIOD_FRAMES;
        const uint64_t tick = a + sample * (hz / NT01_AUDIO_RATE);
        Nt01HalStamp s = nt01_hal_stamp(a, tick, hz);
        assert(s.frame == sample && s.ticks == tick);
        s = nt01_hal_stamp(a, tick + 255499u, hz);
        assert(s.frame == sample && s.ticks == tick);
    }
    Nt01HalStamp s = nt01_hal_stamp(a, a - 1u, hz);
    assert(s.frame == 0u && s.ticks == a);
    s = nt01_hal_stamp(0u, UINT64_MAX, UINT64_MAX);
    assert(s.frame == 47616u && s.ticks <= UINT64_MAX);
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
    puts("NT01 HAL clock/ring regression: PASS");
    return 0;
}
