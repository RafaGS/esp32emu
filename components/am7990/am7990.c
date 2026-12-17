/*
 * The AMD Am7990 LANCE (am7990.h), from the Am7990 Technical Manual
 * (1986): 1.2 the reset, 1.8 the transmit and receive operation (the rings'
 * polling every 1.6 ms, chaining with one lookahead, BUFF, the interpacket
 * gap of 9.6 us, LCAR when RENA stays low while transmitting, the
 * heartbeat's CERR, the CRC and the logical address filter's hash), 1.9 the
 * registers, the initialization block and the descriptors, 4.5.2 the
 * transmit ring's bad formats (OWN without STP handed back with TINT).
 *
 * Choices: CSR1-3 read while the LANCE runs give "undefined data": their
 * stored values here. A single-word DMA cycle takes 600 ns (the manual's
 * minimum), the initialization block's 12 words one each. The receive ring
 * isn't polled while nothing arrives (its reads would change nothing but
 * the page's referenced bit).
 */
#include <string.h>
#include "am7990.h"

#define NEVER   UINT64_MAX

enum {
    MODE_PROM = 0x8000, MODE_INTL = 0x0040, MODE_DRTY = 0x0020, MODE_COLL = 0x0010, MODE_DTCR = 0x0008,
    MODE_LOOP = 0x0004, MODE_DTX = 0x0002, MODE_DRX = 0x0001,
    MD1_OWN = 0x8000, MD1_ERR = 0x4000, MD1_STP = 0x0200, MD1_ENP = 0x0100,
    RMD1_BUFF = 0x0400,
    TMD3_BUFF = 0x8000, TMD3_UFLO = 0x4000, TMD3_LCOL = 0x1000, TMD3_LCAR = 0x0800, TMD3_RTRY = 0x0400,
    CSR0_W1C = AM7990_BABL | AM7990_CERR | AM7990_MISS | AM7990_MERR | AM7990_RINT | AM7990_TINT | AM7990_IDON,
    CSR0_INTS = AM7990_BABL | AM7990_MISS | AM7990_MERR | AM7990_RINT | AM7990_TINT | AM7990_IDON,
};

#define WORD_NS     600u            /* a single-word DMA cycle */
#define POLL_NS     1600000u        /* the transmit ring polled every 1.6 ms */
#define BIT_NS      100u            /* 10 Mbit/s */
#define GAP_NS      9600u           /* the interpacket gap */
#define WAIT_NS     10000u          /* the bus not granted: asked again */

static uint64_t ns(const am7990_t *l, uint64_t n)
{
    return n * l->cfg.time_hz / 1000000000u;
}

static void update_irq(am7990_t *l)
{
    bool on = (l->csr0 & AM7990_INEA) && (l->csr0 & CSR0_INTS);
    if (on != l->irq) {
        l->irq = on;
        if (l->cfg.irq) {
            l->cfg.irq(l->cfg.ctx, on);
        }
    }
}

static bool granted(const am7990_t *l)
{
    return !l->cfg.dma_granted || l->cfg.dma_granted(l->cfg.ctx);
}

/* A memory error: no READY. The transmitter and receiver turn off */
static void memory_error(am7990_t *l)
{
    l->csr0 = (uint16_t)((l->csr0 | AM7990_MERR) & ~(AM7990_TXON | AM7990_RXON));
    l->poll_at = l->sent_at = NEVER;
    update_irq(l);
}

static bool get(am7990_t *l, uint32_t addr, uint8_t *buf, int n)
{
    if (l->cfg.dma_read && l->cfg.dma_read(l->cfg.ctx, addr & 0xFFFFFF, buf, n)) {
        memory_error(l);
        return false;
    }
    if (!l->cfg.dma_read) {
        memset(buf, 0, (size_t)n);
    }
    return true;
}

static bool put(am7990_t *l, uint32_t addr, const uint8_t *buf, int n)
{
    if (l->cfg.dma_write && l->cfg.dma_write(l->cfg.ctx, addr & 0xFFFFFF, buf, n)) {
        memory_error(l);
        return false;
    }
    return true;
}

static bool get16(am7990_t *l, uint32_t addr, uint16_t *w)
{
    uint8_t b[2];
    if (!get(l, addr, b, 2)) {
        return false;
    }
    *w = (uint16_t)(b[0] << 8 | b[1]);
    return true;
}

static bool put16(am7990_t *l, uint32_t addr, uint16_t w)
{
    const uint8_t b[2] = { (uint8_t)(w >> 8), (uint8_t)w };
    return put(l, addr, b, 2);
}

/* A descriptor's word: the ring's base, 8 bytes an entry */
static uint32_t desc(uint32_t ring, int entry, int word)
{
    return (ring + (uint32_t)entry * 8 + (uint32_t)word * 2) & 0xFFFFFF;
}

/* A buffer's 12-bit two's complement byte count (0: 4096) */
static int buffer_bytes(uint16_t bcnt)
{
    return 0x10000 - (bcnt | 0xF000);
}

/* The CRC register after the bytes (reflected, 0x04C11DB7; not inverted) */
static uint32_t crc_reg(const uint8_t *p, int n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        }
    }
    return c;
}

/* STOP and the hard reset: CSR0 to STOP, CSR3 cleared, all activity ended */
static void stop(am7990_t *l)
{
    l->csr0 = AM7990_STOP;
    l->csr3 = 0;
    l->init_at = l->poll_at = l->sent_at = NEVER;
    update_irq(l);
}

void am7990_init(am7990_t *l, const am7990_config_t *cfg)
{
    memset(l, 0, sizeof(*l));
    l->cfg = *cfg;
    am7990_reset(l, 0);
}

void am7990_reset(am7990_t *l, uint64_t now)
{
    l->now = now;
    l->rap = 0;
    stop(l);
}

static void start(am7990_t *l)
{
    l->csr0 = (uint16_t)((l->csr0 & ~AM7990_STOP) | AM7990_STRT);
    if (l->init_at != NEVER) {
        return;                                 /* (after the initialization block: read_init() starts) */
    }
    if (l->initialized) {
        if (!(l->mode & MODE_DTX)) {
            l->csr0 |= AM7990_TXON;
            l->poll_at = l->now;
        }
        if (!(l->mode & MODE_DRX)) {
            l->csr0 |= AM7990_RXON;
        }
    }
}

/* The initialization block, 12 words at IADR (1.9.3) */
static void read_init(am7990_t *l)
{
    if (!granted(l)) {
        l->init_at = l->now + ns(l, WAIT_NS);
        return;
    }
    l->init_at = NEVER;
    uint8_t b[24];
    if (!get(l, (uint32_t)(l->csr2 & 0xFF) << 16 | (l->csr1 & 0xFFFE), b, 24)) {
        return;
    }
    uint16_t w[12];
    for (int i = 0; i < 12; i++) {
        w[i] = (uint16_t)(b[2 * i] << 8 | b[2 * i + 1]);
    }
    l->mode = w[0];
    for (int i = 0; i < 3; i++) {               /* PADR(7:0) the first byte on the wire */
        l->padr[2 * i] = (uint8_t)w[1 + i];
        l->padr[2 * i + 1] = (uint8_t)(w[1 + i] >> 8);
    }
    for (int i = 0; i < 4; i++) {
        l->ladrf[i] = w[4 + i];
    }
    l->rdra = (uint32_t)(w[9] & 0xFF) << 16 | (w[8] & 0xFFF8);
    l->rlen = 1 << (w[9] >> 13);
    l->tdra = (uint32_t)(w[11] & 0xFF) << 16 | (w[10] & 0xFFF8);
    l->tlen = 1 << (w[11] >> 13);
    l->rx = l->tx = 0;
    l->initialized = true;
    l->csr0 |= AM7990_IDON;
    if (l->csr0 & AM7990_STRT) {
        start(l);
    }
    update_irq(l);
}

/* The frame's bytes from a buffer: without BSWP the LANCE's byte address
 * X is the bus's X ^ 1 (DAL7:0 at even addresses for the LANCE, at odd
 * ones on this bus)
 */
static bool get_data(am7990_t *l, uint32_t addr, int n, uint8_t *out)
{
    bool swap = !(l->csr3 & 4);
    while (n > 0) {                             /* (in pieces of up to 64 bytes, whole words) */
        uint8_t buf[66];
        int k = n < 64 ? n : 64;
        uint32_t first = addr & ~1u, last = (addr + (uint32_t)k + 1) & ~1u;
        if (!get(l, first, buf, (int)(last - first))) {
            return false;
        }
        for (int i = 0; i < k; i++) {
            uint32_t a = addr + (uint32_t)i;
            out[i] = buf[(swap ? a ^ 1 : a) - first];
        }
        addr += (uint32_t)k;
        out += k;
        n -= k;
    }
    return true;
}

static bool put_data(am7990_t *l, uint32_t addr, int n, const uint8_t *in)
{
    bool swap = !(l->csr3 & 4);
    for (int i = 0; i < n; i++) {
        uint32_t a = addr + (uint32_t)i;
        if (!put(l, swap ? a ^ 1 : a, &in[i], 1)) {
            return false;
        }
    }
    return true;
}

/* The transmit ring: OWN and STP start a packet; its buffers chained
 * while ENP is clear and the lookahead owns the next (1.8, 4.5.2)
 */
static void poll(am7990_t *l)
{
    if (!granted(l)) {
        l->poll_at = l->now + ns(l, WAIT_NS);
        return;
    }
    l->poll_at = NEVER;
    l->csr0 &= (uint16_t)~AM7990_TDMD;
    for (int skipped = 0; skipped <= l->tlen; skipped++) {
        uint16_t t1;
        if (!get16(l, desc(l->tdra, l->tx, 1), &t1)) {
            return;
        }
        if (!(t1 & MD1_OWN)) {                  /* nothing to send: the next poll in 1.6 ms */
            l->poll_at = l->now + ns(l, POLL_NS);
            return;
        }
        if (t1 & MD1_STP) {
            break;
        }
        if (!put16(l, desc(l->tdra, l->tx, 1), (uint16_t)(t1 & ~MD1_OWN))) {   /* a bad format: handed back */
            return;
        }
        l->csr0 |= AM7990_TINT;
        update_irq(l);
        l->tx = (l->tx + 1) & (l->tlen - 1);
    }
    int entry = l->tx;
    uint16_t t1, t3 = 0;
    if (!get16(l, desc(l->tdra, entry, 1), &t1)) {
        return;
    }
    l->frame_n = 0;
    int total = 0;
    for (;;) {
        uint16_t lo, bc;
        if (!get16(l, desc(l->tdra, entry, 0), &lo) || !get16(l, desc(l->tdra, entry, 2), &bc)) {
            return;
        }
        int n = buffer_bytes(bc);
        int room = AM7990_FRAME_MAX - l->frame_n;
        if (!get_data(l, (uint32_t)(t1 & 0xFF) << 16 | lo, n < room ? n : room, l->frame + l->frame_n)) {
            return;
        }
        l->frame_n += n < room ? n : room;
        total += n;
        if (t1 & MD1_ENP) {
            break;
        }
        int next = (entry + 1) & (l->tlen - 1);
        uint16_t t1n;
        if (!get16(l, desc(l->tdra, next, 1), &t1n)) {
            return;
        }
        if (!(t1n & MD1_OWN)) {                 /* the next buffer not ours: BUFF (and UFLO), transmitter off */
            t3 |= TMD3_BUFF | TMD3_UFLO;
            l->csr0 &= (uint16_t)~AM7990_TXON;
            break;
        }
        if (!put16(l, desc(l->tdra, entry, 1), (uint16_t)(t1 & ~MD1_OWN))) {
            return;
        }
        entry = next;
        t1 = t1n;
    }
    l->sent_entry = entry;
    l->sent_tmd1 = t1;
    l->sent_tmd3 = t3;
    int bytes = 8 + total + ((l->mode & MODE_DTCR) ? 0 : 4);           /* preamble and sync, the frame, its CRC */
    l->sent_at = l->now + ns(l, (uint64_t)bytes * 8 * BIT_NS);
}

static bool accepted(const am7990_t *l, const uint8_t *dest)
{
    if (l->mode & MODE_PROM) {
        return true;
    }
    if (!(dest[0] & 1)) {
        return memcmp(dest, l->padr, 6) == 0;
    }
    static const uint8_t all[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    if (memcmp(dest, all, 6) == 0) {
        return true;                            /* broadcast: always */
    }
    unsigned bit = crc_reg(dest, 6) >> 26;      /* the CRC's high 6 bits pick the filter's bit */
    return (l->ladrf[bit >> 4] >> (bit & 15)) & 1;
}

/* A frame into the receive ring (from internal loopback) */
static void receive(am7990_t *l, const uint8_t *data, int total)
{
    if (total < 6 || !accepted(l, data)) {
        return;
    }
    int entry = l->rx;
    uint16_t r1;
    if (!get16(l, desc(l->rdra, entry, 1), &r1)) {
        return;
    }
    if (!(r1 & MD1_OWN)) {                      /* no buffer: missed */
        l->csr0 |= AM7990_MISS;
        update_irq(l);
        return;
    }
    uint16_t stp = MD1_STP;
    for (int off = 0;;) {
        uint16_t lo, bc;
        if (!get16(l, desc(l->rdra, entry, 0), &lo) || !get16(l, desc(l->rdra, entry, 2), &bc)) {
            return;
        }
        int n = buffer_bytes(bc);
        n = n < total - off ? n : total - off;
        if (!put_data(l, (uint32_t)(r1 & 0xFF) << 16 | lo, n, data + off)) {
            return;
        }
        off += n;
        if (off == total) {
            if (!put16(l, desc(l->rdra, entry, 3), (uint16_t)(total & 0xFFF)) ||
                !put16(l, desc(l->rdra, entry, 1), (uint16_t)((r1 & 0xFF) | stp | MD1_ENP))) {
                return;
            }
            break;
        }
        int next = (entry + 1) & (l->rlen - 1);
        uint16_t r1n;
        if (!get16(l, desc(l->rdra, next, 1), &r1n)) {
            return;
        }
        if (!(r1n & MD1_OWN)) {                 /* chaining without the next buffer: BUFF */
            put16(l, desc(l->rdra, entry, 1), (uint16_t)((r1 & 0xFF) | stp | MD1_ERR | RMD1_BUFF));
            break;
        }
        if (!put16(l, desc(l->rdra, entry, 1), (uint16_t)((r1 & 0xFF) | stp))) {
            return;
        }
        stp = 0;
        entry = next;
        r1 = r1n;
    }
    l->rx = (entry + 1) & (l->rlen - 1);
    l->csr0 |= AM7990_RINT;
    update_irq(l);
}

/* The frame's last bit sent: the status into TMD3 (on an error) and TMD1 */
static void sent(am7990_t *l)
{
    l->sent_at = NEVER;
    bool internal = (l->mode & (MODE_LOOP | MODE_INTL)) == (MODE_LOOP | MODE_INTL);
    bool wire = l->cfg.wire_send != NULL;
    bool looped = internal || (wire && (l->mode & MODE_LOOP));     /* (external loopback: the cable returns it) */
    uint16_t t3 = l->sent_tmd3, t1 = (uint16_t)(l->sent_tmd1 & ~MD1_OWN);
    if (!internal && !wire) {                   /* no transceiver: no carrier while sending, no heartbeat */
        t3 |= TMD3_LCAR;
        l->csr0 |= AM7990_CERR;
    }
    if (wire && !(l->mode & MODE_LOOP)) {       /* onto the host's network: the frame without its CRC */
        int n = l->frame_n - ((l->mode & MODE_DTCR) ? 4 : 0);
        if (n >= 14 && n <= AM7990_FRAME_MAX - 22) {
            l->cfg.wire_send(l->cfg.ctx, l->frame, n);
        }
    }
    if (t3 & (TMD3_LCOL | TMD3_LCAR | TMD3_UFLO | TMD3_RTRY)) {
        t1 |= MD1_ERR;
    }
    if (t3 && !put16(l, desc(l->tdra, l->sent_entry, 3), t3)) {
        return;
    }
    if (!put16(l, desc(l->tdra, l->sent_entry, 1), t1)) {
        return;
    }
    l->tx = (l->sent_entry + 1) & (l->tlen - 1);
    l->csr0 |= AM7990_TINT;
    if (looped && (l->csr0 & AM7990_RXON)) {
        int n = l->frame_n;
        if (!(l->mode & MODE_DTCR)) {           /* the CRC generated goes into memory with the frame */
            uint32_t crc = ~crc_reg(l->frame, n);
            for (int i = 0; i < 4; i++) {
                l->frame[n + i] = (uint8_t)(crc >> (8 * i));
            }
            n += 4;
        }
        receive(l, l->frame, n);
    }
    if (l->csr0 & AM7990_TXON) {
        l->poll_at = l->now + ns(l, GAP_NS);
    }
    update_irq(l);
}

int am7990_wire_receive(am7990_t *l, const uint8_t *frame, int len, uint64_t now)
{
    am7990_sync(l, now);
    if (!l->cfg.wire_send || len < 14 || len > AM7990_FRAME_MAX - 22 || !(l->csr0 & AM7990_RXON) ||
        (l->mode & MODE_LOOP) || !accepted(l, frame)) {
        return AM7990_WIRE_DROPPED;
    }
    if (!granted(l)) {
        return AM7990_WIRE_BUSY;
    }
    uint16_t r1;
    if (!get16(l, desc(l->rdra, l->rx, 1), &r1)) {
        return AM7990_WIRE_DROPPED;                     /* (MERR) */
    }
    if (!(r1 & MD1_OWN)) {
        return AM7990_WIRE_BUSY;
    }
    uint8_t buf[AM7990_FRAME_MAX + 4];
    int n = len < 60 ? 60 : len;
    memcpy(buf, frame, (size_t)len);
    memset(buf + len, 0, (size_t)(n - len));
    uint32_t crc = ~crc_reg(buf, n);                    /* (the frame's FCS, as the LANCE stores it) */
    for (int i = 0; i < 4; i++) {
        buf[n + i] = (uint8_t)(crc >> (8 * i));
    }
    receive(l, buf, n + 4);
    return AM7990_WIRE_TAKEN;
}

uint64_t am7990_next_event(const am7990_t *l)
{
    uint64_t t = l->init_at < l->poll_at ? l->init_at : l->poll_at;
    return l->sent_at < t ? l->sent_at : t;
}

void am7990_sync(am7990_t *l, uint64_t now)
{
    for (;;) {
        uint64_t t = am7990_next_event(l);
        if (t > now) {
            break;
        }
        l->now = t;
        if (t == l->init_at) {
            read_init(l);
        } else if (t == l->sent_at) {
            sent(l);
        } else {
            poll(l);
        }
    }
    l->now = now > l->now ? now : l->now;
}

static uint16_t csr0_value(const am7990_t *l)
{
    uint16_t v = l->csr0;
    if (v & (AM7990_BABL | AM7990_CERR | AM7990_MISS | AM7990_MERR)) {
        v |= AM7990_ERR;
    }
    if (v & CSR0_INTS) {
        v |= AM7990_INTR;
    }
    return v;
}

static void csr0_write(am7990_t *l, uint16_t v)
{
    if (v & AM7990_STOP) {                      /* STOP overrides INIT and STRT */
        stop(l);
        return;
    }
    l->csr0 &= (uint16_t)~(v & CSR0_W1C);
    if ((v & AM7990_INIT) && (l->csr0 & AM7990_STOP)) {
        l->csr0 = (uint16_t)((l->csr0 & ~AM7990_STOP) | AM7990_INIT);
        l->init_at = l->now + ns(l, 12 * WORD_NS);
    }
    if ((v & AM7990_STRT) && !(l->csr0 & AM7990_STRT)) {
        start(l);
    }
    if (!(l->csr0 & AM7990_STOP)) {             /* (INEA can't be set while stopped) */
        l->csr0 = (uint16_t)((l->csr0 & ~AM7990_INEA) | (v & AM7990_INEA));
    }
    if ((v & AM7990_TDMD) && (l->csr0 & AM7990_TXON) && l->sent_at == NEVER) {
        l->csr0 |= AM7990_TDMD;
        l->poll_at = l->now;
    }
    update_irq(l);
}

uint16_t am7990_read(am7990_t *l, int adr, uint64_t now)
{
    am7990_sync(l, now);
    if (adr) {
        return l->rap;
    }
    switch (l->rap) {
    case 0: return csr0_value(l);
    case 1: return l->csr1;
    case 2: return l->csr2;
    default: return l->csr3;
    }
}

void am7990_write(am7990_t *l, int adr, uint16_t v, uint64_t now)
{
    am7990_sync(l, now);
    if (adr) {
        l->rap = v & 3;
        return;
    }
    if (l->rap == 0) {
        csr0_write(l, v);
        return;
    }
    if (!(l->csr0 & AM7990_STOP)) {             /* CSR1-3 only while stopped */
        return;
    }
    switch (l->rap) {
    case 1: l->csr1 = v & 0xFFFE; break;
    case 2: l->csr2 = v & 0x00FF; break;
    default: l->csr3 = v & 0x0007; break;
    }
}
