/*
 * The Z8530 SCC, asynchronous mode (z8530.h), from Zilog's SCC/ESCC User
 * Manual: its write registers WR0-WR15, read registers RR0-RR3, RR8, RR10,
 * RR12, RR13, RR15 (the NMOS part's images at RR4-RR7, RR9, RR11, RR14),
 * the commands in WR0 and WR9, the baud rate generator (its zero count
 * too), the interrupt pending bits and RR2's vector modified by status.
 */
#include <string.h>
#include "z8530.h"

#define NEVER   UINT64_MAX

static void update_irq(z8530_t *s);

/* ---- Timing: a character's time on the line, in the machine's units (0: no clock) ---- */

static uint64_t char_time(const z8530_t *s, const z8530_channel_t *c, bool rx)
{
    const uint8_t *wr = c->wr;
    int source = rx ? (wr[11] >> 5) & 3 : (wr[11] >> 3) & 3;  /* 0 RTxC, 1 TRxC, 2 the BRG, 3 the DPLL */
    uint64_t num, den;                                          /* the bit clock: num / den Hz */
    if (source == 2) {
        uint32_t in = (wr[14] & 0x02) ? s->cfg.pclk : s->cfg.rtxc;
        if (!(wr[14] & 0x01) || !in) {
            return 0;
        }
        num = in;
        den = 2u * ((uint32_t)(wr[12] | wr[13] << 8) + 2);
    } else if (source == 0 && s->cfg.rtxc) {
        num = s->cfg.rtxc;
        den = 1;
    } else {
        return 0;
    }
    static const uint8_t mode_div[4] = { 1, 16, 32, 64 };
    den *= mode_div[wr[4] >> 6];
    /* half bits: start, data, parity, stop */
    int bits = rx ? ((const uint8_t[]){ 5, 7, 6, 8 })[wr[3] >> 6] : ((const uint8_t[]){ 5, 7, 6, 8 })[(wr[5] >> 5) & 3];
    int halves = 2 * (1 + bits + (wr[4] & 1)) + ((const uint8_t[]){ 2, 2, 3, 4 })[(wr[4] >> 2) & 3];
    return ((uint64_t)s->cfg.time_hz * (uint64_t)halves * den + num) / (2 * num);
}

/* ---- The baud rate generator's zero count ----
 *
 * The counter counts its clock (PCLK or RTxC, WR14 bit 1) down from the
 * time constant (WR12, WR13) and reloads it at each zero, so a zero count
 * comes every TC + 2 of its clocks from the enable (WR14 bit 0): "the
 * output toggles at each zero count", the rate clock / (2 (TC + 2)). With
 * ZC IE (WR15 bit 1) and the external/status interrupts on (WR1 bit 0), a
 * zero count sets the external/status interrupt pending bit, latched as
 * the other sources are (RR0's zero count bit itself only lasts the count:
 * read as 0). FreeMiNT's SCC driver counts 40 of them against the 200 Hz
 * clock to learn the chip's PCLK. Only a source armed so becomes an event:
 * a machine whose driver never sets ZC IE plans none.
 */

static uint32_t brg_clock(const z8530_t *s, const z8530_channel_t *c)
{
    if (!(c->wr[14] & 0x01)) {
        return 0;
    }
    return (c->wr[14] & 0x02) ? s->cfg.pclk : s->cfg.rtxc;
}

/* The first zero count after `now`, in the machine's time (exact, without
 * overflowing: the elapsed time split into whole seconds and the rest) */
static uint64_t zc_after(const z8530_t *s, const z8530_channel_t *c, uint64_t now)
{
    uint64_t clk = brg_clock(s, c), hz = s->cfg.time_hz;
    uint64_t tc2 = (uint64_t)(c->wr[12] | c->wr[13] << 8) + 2;
    uint64_t e = now > c->brg_start ? now - c->brg_start : 0;
    /* zero counts so far: floor(e * clk / (tc2 * hz)) */
    uint64_t a = e / hz, b = e % hz;
    uint64_t A = a * clk;
    uint64_t k = A / tc2 + ((A % tc2) * hz + b * clk) / (tc2 * hz);
    /* the next one's time: brg_start + ceil((k + 1) * tc2 * hz / clk) */
    uint64_t K = (k + 1) * tc2;
    uint64_t t = c->brg_start + (K / clk) * hz + ((K % clk) * hz + clk - 1) / clk;
    return t > now ? t : now + 1;
}

static void zc_plan(z8530_t *s, z8530_channel_t *c)
{
    bool armed = (c->wr[15] & 0x02) && (c->wr[1] & 0x01) && !c->ext_ip && brg_clock(s, c) && s->cfg.time_hz;
    c->zc_next = armed ? zc_after(s, c, s->now) : NEVER;
}

/* ---- The transmitter ---- */

static void tx_start(z8530_t *s, z8530_channel_t *c, uint64_t now)
{
    if (c->tx_shifting || !c->tx_full || !(c->wr[5] & 0x08)) {
        return;
    }
    uint64_t t = char_time(s, c, false);
    if (!t) {
        return;                                     /* no clock: nothing leaves */
    }
    c->tx_shift = c->tx_buf;
    c->tx_full = false;
    c->tx_shifting = true;
    c->tx_end = now + t;
    if (c->tx_armed && (c->wr[1] & 0x02)) {
        c->tx_ip = true;                            /* the buffer empty again (Tx interrupts enabled) */
    }
}

static void tx_done(z8530_t *s, int ch, uint64_t at)
{
    z8530_channel_t *c = &s->ch[ch];
    c->tx_shifting = false;
    if (s->cfg.tx) {
        s->cfg.tx(s->cfg.ctx, ch, c->tx_shift);
    }
    tx_start(s, c, at);
}

static void tx_write(z8530_t *s, z8530_channel_t *c, uint8_t v, uint64_t now)
{
    c->tx_buf = v;
    c->tx_full = true;
    c->tx_ip = false;
    c->tx_armed = true;
    tx_start(s, c, now);
}

/* ---- The receiver ---- */

static void rx_plan(z8530_t *s, z8530_channel_t *c, uint64_t now)
{
    if (c->rx_head == c->rx_tail || !(c->wr[3] & 0x01) || c->rx_n == 3) {
        return;
    }
    uint64_t t = char_time(s, c, true);
    if (t && (c->rx_next == NEVER || c->rx_next < now)) {
        c->rx_next = now + t;
    }
}

static void rx_land(z8530_t *s, z8530_channel_t *c)
{
    while (c->rx_head != c->rx_tail && (c->wr[3] & 0x01) && c->rx_n < 3 && c->rx_next <= s->now) {
        c->rx_fifo[c->rx_n++] = c->rx_queue[c->rx_tail++ % sizeof(c->rx_queue)];
        uint64_t t = char_time(s, c, true);
        c->rx_next = t ? c->rx_next + t : NEVER;
    }
    if (c->rx_head == c->rx_tail || c->rx_n == 3) {
        c->rx_next = NEVER;
    }
}

static uint8_t rx_read(z8530_t *s, z8530_channel_t *c)
{
    uint8_t v = c->rx_fifo[0];
    if (c->rx_n > 0) {
        memmove(c->rx_fifo, c->rx_fifo + 1, 2);
        c->rx_n--;
        c->rx_first = false;                        /* (the first character's interrupt: taken) */
        rx_plan(s, c, s->now);
    }
    return v;
}

/* ---- Status ---- */

static uint8_t rr0_live(const z8530_channel_t *c)
{
    return (uint8_t)((c->rx_n > 0 ? 0x01 : 0) | (c->tx_full ? 0 : 0x04) | (c->dcd ? 0x08 : 0) | (c->cts ? 0x20 : 0) |
                     0x40 | (c->brk ? 0x80 : 0));
}

static uint8_t rr0(const z8530_channel_t *c)
{
    uint8_t live = rr0_live(c);
    return c->ext_ip ? (uint8_t)((live & 0x47) | (c->rr0_latched & 0xB8)) : live;
}

static bool rx_ip(const z8530_channel_t *c, bool *special)
{
    *special = c->rx_overrun;
    switch ((c->wr[1] >> 3) & 3) {
    case 1: return c->rx_overrun || (c->rx_first && c->rx_n > 0);
    case 2: return c->rx_overrun || c->rx_n > 0;
    case 3: return c->rx_overrun;
    default: return false;
    }
}

/* RR3's bits: A's Rx, Tx, Ext in 5-3, B's in 2-0 */
static uint8_t pending(const z8530_t *s)
{
    uint8_t ip = 0;
    for (int ch = 0; ch < 2; ch++) {
        const z8530_channel_t *c = &s->ch[ch];
        bool special;
        int sh = ch == Z8530_A ? 3 : 0;
        ip |= (uint8_t)((rx_ip(c, &special) ? 4 : 0) | ((c->tx_ip && (c->wr[1] & 0x02)) ? 2 : 0) |
                        ((c->ext_ip && (c->wr[1] & 0x01)) ? 1 : 0)) << sh;
    }
    return ip;
}

/* RR2 in channel B: the vector with the highest pending source's code */
static uint8_t vector_b(const z8530_t *s)
{
    uint8_t ip = pending(s);
    bool sp_a, sp_b;
    rx_ip(&s->ch[Z8530_A], &sp_a);
    rx_ip(&s->ch[Z8530_B], &sp_b);
    int code = 3;                                   /* none: B's special condition */
    if (ip & 0x20) code = sp_a ? 7 : 6;
    else if (ip & 0x10) code = 4;
    else if (ip & 0x08) code = 5;
    else if (ip & 0x04) code = sp_b ? 3 : 2;
    else if (ip & 0x02) code = 0;
    else if (ip & 0x01) code = 1;
    if (s->wr9 & 0x10) {                            /* status high: V4 V5 V6 */
        return (uint8_t)((s->wr2 & 0x8F) | ((code & 4) << 2) | ((code & 2) << 4) | ((code & 1) << 6));
    }
    return (uint8_t)((s->wr2 & 0xF1) | code << 1);
}

uint8_t z8530_vector(const z8530_t *s, bool *none)
{
    *none = (s->wr9 & 0x02) != 0;
    return (s->wr9 & 0x01) ? vector_b(s) : s->wr2;
}

static void update_irq(z8530_t *s)
{
    bool on = (s->wr9 & 0x08) && pending(s);
    if (on != s->irq) {
        s->irq = on;
        if (s->cfg.irq) {
            s->cfg.irq(s->cfg.ctx, on);
        }
    }
}

/* ---- Resets ---- */

static void channel_reset(z8530_t *s, z8530_channel_t *c, bool hard)
{
    uint8_t *wr = c->wr;
    wr[0] = 0;
    wr[1] &= 0x24;
    wr[3] &= 0xFE;
    wr[4] |= 0x04;
    wr[5] &= 0x61;
    wr[10] = hard ? 0 : wr[10] & 0x60;
    if (hard) {
        wr[11] = 0x08;
        wr[14] = 0x30;
    } else {
        wr[14] = (uint8_t)((wr[14] & 0xC3) | 0x20);
    }
    wr[15] = 0xF8;
    c->ptr = 0;
    c->tx_full = c->tx_shifting = c->tx_ip = c->tx_armed = false;
    c->rx_n = 0;
    c->rx_overrun = c->rx_first = false;
    c->rx_next = NEVER;
    c->ext_ip = false;
    c->zc_next = NEVER;                             /* (WR14's BRG enable and WR15's ZC IE cleared) */
    (void)s;
}

void z8530_reset(z8530_t *s, uint64_t now)
{
    s->now = now;
    s->wr9 &= 0x03;
    for (int ch = 0; ch < 2; ch++) {
        channel_reset(s, &s->ch[ch], true);
    }
    update_irq(s);
}

void z8530_init(z8530_t *s, const z8530_config_t *cfg)
{
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    for (int ch = 0; ch < 2; ch++) {
        s->ch[ch].dcd = s->ch[ch].cts = true;
        s->ch[ch].rx_next = NEVER;
        s->ch[ch].zc_next = NEVER;
    }
    z8530_reset(s, 0);
}

/* ---- Time ---- */

uint64_t z8530_next_event(const z8530_t *s)
{
    uint64_t t = NEVER;
    for (int ch = 0; ch < 2; ch++) {
        const z8530_channel_t *c = &s->ch[ch];
        if (c->tx_shifting && c->tx_end < t) {
            t = c->tx_end;
        }
        if (c->rx_next < t) {
            t = c->rx_next;
        }
        if (c->zc_next < t) {
            t = c->zc_next;
        }
    }
    return t;
}

void z8530_sync(z8530_t *s, uint64_t now)
{
    for (;;) {
        uint64_t t = z8530_next_event(s);
        if (t > now) {
            break;
        }
        s->now = t;
        for (int ch = 0; ch < 2; ch++) {
            z8530_channel_t *c = &s->ch[ch];
            if (c->tx_shifting && c->tx_end == t) {
                tx_done(s, ch, t);
            }
            if (c->rx_next == t) {
                rx_land(s, c);
            }
            if (c->zc_next == t) {
                if (!c->ext_ip) {
                    c->ext_ip = true;               /* a zero count: latched with the status */
                    c->rr0_latched = rr0_live(c);
                }
                c->zc_next = NEVER;                 /* (until the pending bit is reset) */
            }
        }
    }
    s->now = now > s->now ? now : s->now;
    update_irq(s);
}

/* ---- The bus ---- */

static void write_reg(z8530_t *s, int ch, int reg, uint8_t v)
{
    z8530_channel_t *c = &s->ch[ch];
    switch (reg) {
    case 0: {
        c->wr[0] = v;
        c->ptr = (uint8_t)(v & 7);
        switch ((v >> 3) & 7) {
        case 1: c->ptr |= 8; break;                 /* point high */
        case 2: c->ext_ip = false; zc_plan(s, c); break;    /* reset external/status interrupts */
        case 4: c->rx_first = true; break;          /* enable interrupt on next Rx character */
        case 5: c->tx_ip = false; c->tx_armed = false; break;   /* reset Tx interrupt pending */
        case 6: c->rx_overrun = false; break;       /* error reset */
        default: break;                             /* null, abort (SDLC), reset highest IUS (none) */
        }
        return;
    }
    case 1:
        if (((v >> 3) & 3) == 1 && ((c->wr[1] >> 3) & 3) != 1) {
            c->rx_first = true;                     /* (first-character mode chosen: armed) */
        }
        c->wr[1] = v;
        zc_plan(s, c);
        break;
    case 2:
        s->wr2 = v;
        break;
    case 8:
        tx_write(s, c, v, s->now);
        break;
    case 9:
        switch (v >> 6) {
        case 1: channel_reset(s, &s->ch[Z8530_B], false); break;
        case 2: channel_reset(s, &s->ch[Z8530_A], false); break;
        case 3: z8530_reset(s, s->now); break;
        default: break;
        }
        s->wr9 = v & 0x3F;
        break;
    case 3:
        c->wr[3] = v;
        rx_plan(s, c, s->now);
        break;
    case 5:
        c->wr[5] = v;
        tx_start(s, c, s->now);
        break;
    case 12: case 13: case 14: {
        bool was = brg_clock(s, c) != 0;
        c->wr[reg] = v;
        if (reg != 14 || !was) {
            c->brg_start = s->now;                  /* counting from the enable or the new constant */
        }
        zc_plan(s, c);
        break;
    }
    case 15:
        c->wr[15] = v;
        zc_plan(s, c);
        break;
    default:
        c->wr[reg] = v;
        break;
    }
    c->ptr = 0;
}

static uint8_t read_reg(z8530_t *s, int ch, int reg)
{
    z8530_channel_t *c = &s->ch[ch];
    c->ptr = 0;
    switch (reg) {
    case 0: case 4:
        return rr0(c);
    case 1: case 5:
        return (uint8_t)(0x06 | (c->tx_full || c->tx_shifting ? 0 : 0x01) | (c->rx_overrun ? 0x20 : 0));
    case 2: case 6:
        return ch == Z8530_A ? s->wr2 : vector_b(s);
    case 3: case 7:
        return ch == Z8530_A ? pending(s) : 0;
    case 8:
        return rx_read(s, c);
    case 10: case 14:
        return 0;
    case 12:
        return c->wr[12];
    case 9: case 13:
        return c->wr[13];
    default:                                        /* 11, 15 */
        return c->wr[15] & 0xFA;
    }
}

uint8_t z8530_read(z8530_t *s, int ch, bool data, uint64_t now)
{
    z8530_sync(s, now);
    uint8_t v = data ? rx_read(s, &s->ch[ch & 1]) : read_reg(s, ch & 1, s->ch[ch & 1].ptr);
    update_irq(s);
    return v;
}

void z8530_write(z8530_t *s, int ch, bool data, uint8_t v, uint64_t now)
{
    z8530_sync(s, now);
    if (data) {
        tx_write(s, &s->ch[ch & 1], v, now);
    } else {
        write_reg(s, ch & 1, s->ch[ch & 1].ptr, v);
    }
    update_irq(s);
}

bool z8530_receive(z8530_t *s, int ch, uint8_t byte, uint64_t now)
{
    z8530_sync(s, now);
    z8530_channel_t *c = &s->ch[ch & 1];
    if (c->rx_head - c->rx_tail >= sizeof(c->rx_queue)) {
        return false;
    }
    c->rx_queue[c->rx_head++ % sizeof(c->rx_queue)] = byte;
    rx_plan(s, c, now);
    return true;
}

void z8530_set_lines(z8530_t *s, int ch, bool dcd, bool cts, bool brk, uint64_t now)
{
    z8530_sync(s, now);
    z8530_channel_t *c = &s->ch[ch & 1];
    uint8_t before = rr0_live(c);
    c->dcd = dcd;
    c->cts = cts;
    c->brk = brk;
    uint8_t changed = before ^ rr0_live(c);
    if ((changed & c->wr[15] & 0xA8) && (c->wr[1] & 0x01) && !c->ext_ip) {
        c->ext_ip = true;                           /* latched with the new status */
        c->rr0_latched = rr0_live(c);
        c->zc_next = NEVER;
    }
    update_irq(s);
}
