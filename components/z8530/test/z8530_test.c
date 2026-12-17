/*
 * The Z8530's baud rate generator zero count (z8530.c), against the
 * manual's rule worked out here apart: a zero count every TC + 2 of the
 * BRG's clocks from its enable; with ZC IE (WR15 bit 1) and WR1's external/
 * status interrupts, the first one sets the pending bit (RR3 bit 3 for
 * channel A, bit 0 for B), latched until WR0's reset command, then the next
 * one sets it again; none while ZC IE, WR1 bit 0 or the BRG is off. As the
 * Atari TT's FreeMiNT SCC driver uses it: WR12/13 $FFFF, WR14 $03, WR15 $02,
 * WR1 $01, then 40 zero counts against the 200 Hz clock tell PCLK.
 * Build and run: make -C components/z8530/test test
 */
#include <stdio.h>
#include <stdint.h>
#include "z8530.h"

static int failures, checks, irq_on, irq_edges;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static void irq(void *ctx, bool on)
{
    (void)ctx;
    irq_edges += on && !irq_on;
    irq_on = on;
}

static void wr(z8530_t *s, int ch, int reg, uint8_t v, uint64_t now)
{
    if (reg) {
        z8530_write(s, ch, false, (uint8_t)reg, now);
    }
    z8530_write(s, ch, false, v, now);
}

static uint8_t rr(z8530_t *s, int ch, int reg, uint64_t now)
{
    if (reg) {
        z8530_write(s, ch, false, (uint8_t)reg, now);
    }
    return z8530_read(s, ch, false, now);
}

/* The k-th zero count after `start`, in machine time units, the manual's way
 * (__int128: no overflow to think about here) */
static uint64_t zc_time(uint64_t start, uint64_t k, uint32_t tc, uint32_t clk, uint32_t hz)
{
    unsigned __int128 t = (unsigned __int128)k * (tc + 2) * hz;
    return start + (uint64_t)((t + clk - 1) / clk);
}

#define PCLK    8053976u            /* the TT's */
#define HZ      8021247u            /* the ST's bus clock: the TT's machine time */

static void setup(z8530_t *s, int ch, uint16_t tc, uint64_t now)
{
    wr(s, ch, 12, tc & 0xFF, now);
    wr(s, ch, 13, tc >> 8, now);
    wr(s, ch, 14, 0x03, now);       /* the BRG on PCLK, enabled */
    wr(s, ch, 15, 0x02, now);       /* ZC IE */
    wr(s, ch, 1, 0x01, now);        /* external/status interrupts */
}

int main(void)
{
    z8530_config_t cfg = { .pclk = PCLK, .rtxc = 3672000, .time_hz = HZ, .irq = irq };
    z8530_t s;

    /* FreeMiNT's probe: 40 zero counts, each found by polling RR3 and
     * reset, in 65.1 ticks of 200 Hz at 8.053976 MHz (35.6 at 14.7456) */
    z8530_init(&s, &cfg);
    uint64_t t0 = 1000;
    setup(&s, Z8530_A, 0xFFFF, t0);
    uint64_t now = t0, last = 0;
    int seen = 0, early = 0;
    for (int k = 1; k <= 40; k++) {
        uint64_t want = zc_time(t0, k, 0xFFFF, PCLK, HZ);
        CHECK(z8530_next_event(&s) == want, "zero count %d planned at %llu, expected %llu", k,
              (unsigned long long)z8530_next_event(&s), (unsigned long long)want);
        early += (rr(&s, Z8530_A, 3, want - 1) & 0x08) != 0;
        now = want;
        if (rr(&s, Z8530_A, 3, now) & 0x08) {
            seen++;
            last = now;
        }
        z8530_write(&s, Z8530_A, false, 0x10, now);     /* reset external/status interrupts */
        CHECK(!(rr(&s, Z8530_A, 3, now) & 0x08), "zero count %d: the pending bit still set after its reset", k);
    }
    CHECK(seen == 40 && early == 0, "40 zero counts: %d seen at their times, %d seen early", seen, early);
    double ticks = (double)(last - t0) / HZ * 200.0;
    CHECK(ticks > 64.5 && ticks < 66.0, "40 zero counts of $FFFF at 8.053976 MHz in %.1f ticks of 200 Hz", ticks);

    /* Latched: two zero counts unread leave the bit set, the next reset
     * re-arms for the one after now, not the ones passed */
    uint64_t later = zc_time(t0, 43, 0xFFFF, PCLK, HZ) + 10;
    CHECK(rr(&s, Z8530_A, 3, later) & 0x08, "a zero count unread: the bit not set");
    CHECK(z8530_next_event(&s) == UINT64_MAX, "latched: still a zero count planned");
    z8530_write(&s, Z8530_A, false, 0x10, later);
    CHECK(z8530_next_event(&s) == zc_time(t0, 44, 0xFFFF, PCLK, HZ), "after the reset: the next one not the 44th");

    /* Off: ZC IE cleared, WR1 bit 0 cleared, the BRG disabled */
    wr(&s, Z8530_A, 15, 0x00, later);
    CHECK(z8530_next_event(&s) == UINT64_MAX, "ZC IE off: a zero count still planned");
    CHECK(!(rr(&s, Z8530_A, 3, later + HZ) & 0x08), "ZC IE off: the bit set");
    wr(&s, Z8530_A, 15, 0x02, later + HZ);
    wr(&s, Z8530_A, 1, 0x00, later + HZ);
    CHECK(z8530_next_event(&s) == UINT64_MAX, "WR1 bit 0 off: a zero count still planned");
    wr(&s, Z8530_A, 1, 0x01, later + HZ);
    wr(&s, Z8530_A, 14, 0x02, later + HZ);
    CHECK(z8530_next_event(&s) == UINT64_MAX, "the BRG off: a zero count still planned");

    /* Channel B, RTxC, a small constant, from its own enable; the
     * interrupt line with MIE (WR9 bit 3), down at the reset */
    z8530_init(&s, &cfg);
    irq_on = irq_edges = 0;
    uint64_t tb = 5000;
    wr(&s, Z8530_B, 12, 10, tb);
    wr(&s, Z8530_B, 13, 0, tb);
    wr(&s, Z8530_B, 14, 0x01, tb + 7);      /* RTxC, enabled at tb + 7 */
    wr(&s, Z8530_B, 15, 0x02, tb + 7);
    wr(&s, Z8530_B, 1, 0x01, tb + 7);
    wr(&s, Z8530_A, 9, 0x08, tb + 7);       /* MIE */
    uint64_t wb = zc_time(tb + 7, 1, 10, 3672000, HZ);
    CHECK(z8530_next_event(&s) == wb, "channel B on RTxC: planned at %llu, expected %llu",
          (unsigned long long)z8530_next_event(&s), (unsigned long long)wb);
    z8530_sync(&s, wb);
    CHECK(irq_on && irq_edges == 1, "channel B's zero count with MIE: the interrupt line %d", irq_on);
    CHECK((rr(&s, Z8530_A, 3, wb) & 0x09) == 0x01, "channel B's zero count: RR3 %02x, expected B's external bit",
          rr(&s, Z8530_A, 3, wb));
    z8530_write(&s, Z8530_B, false, 0x10, wb);
    CHECK(!irq_on, "the reset: the interrupt line still on");

    /* Days of machine time since the enable: the arithmetic doesn't
     * overflow (seconds and the rest apart) */
    z8530_init(&s, &cfg);
    setup(&s, Z8530_A, 0x1234, 0);
    uint64_t days = (uint64_t)HZ * 86400 * 30;          /* 30 days */
    z8530_write(&s, Z8530_A, false, 0x10, days);     /* (the first one latched long ago) */
    uint64_t k = (uint64_t)((unsigned __int128)days * PCLK / ((0x1234 + 2) * (unsigned __int128)HZ)) + 1;
    uint64_t want = zc_time(0, k, 0x1234, PCLK, HZ);
    if (want <= days) {
        want = zc_time(0, k + 1, 0x1234, PCLK, HZ);
    }
    CHECK(z8530_next_event(&s) == want, "after 30 days: planned at %llu, expected %llu",
          (unsigned long long)z8530_next_event(&s), (unsigned long long)want);

    /* A modem line's change still latches (the other external source),
     * and with it latched no zero count is planned */
    z8530_init(&s, &cfg);
    setup(&s, Z8530_A, 0xFFFF, 0);
    wr(&s, Z8530_A, 15, 0x0A, 0);            /* ZC IE and DCD IE */
    z8530_set_lines(&s, Z8530_A, false, true, false, 100);
    CHECK((rr(&s, Z8530_A, 3, 100) & 0x08) && z8530_next_event(&s) == UINT64_MAX,
          "DCD's change: RR3 %02x, a zero count planned %d", rr(&s, Z8530_A, 3, 100),
          z8530_next_event(&s) != UINT64_MAX);

    printf("%s: %d checks, %d failed\n", failures ? "FAILED" : "all right", checks, failures);
    return failures != 0;
}
