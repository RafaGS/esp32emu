/*
 * Motorola DSP56001 core (dsp56k.h). Sections in brackets are the design
 * sketch's (docs/dsp56001-sketch-2026-12-07.md), [UM]/[FM] Motorola's
 * manuals as the sketch cites them.
 *
 * Accumulators hold the 56-bit value shifted left 8 in an int64_t ("s"
 * below): a 56-bit overflow is a 64-bit one, the carry out of bit 55 the
 * carry out of bit 63, A1 is bits 55-32 of s, A0 bits 31-8, A2 bits 63-56.
 */
#include <stdlib.h>
#include <string.h>
#include "dsp56k.h"

#define W24         0xFFFFFFu
#define W48         0xFFFFFFFFFFFFull

#ifdef DSP56K_PATHSTAT
static dsp56k_pathstat_t s_ps;                          /* (one DSP: the measurement's) */
static inline uint32_t ps_clock(void)
{
#if defined(__riscv)
    uint32_t c;
    __asm__ volatile("csrr %0, cycle" : "=r"(c));
    return c;
#elif defined(__x86_64__) || defined(__i386__)
    return (uint32_t)__builtin_ia32_rdtsc();
#else
    return 0;
#endif
}
static int s_ps_where = DSP56K_PS_F_STEP;              /* (where the next frames() is called from) */
static int ps_where(const dsp56k_t *d);
#define PS_TIME(k, call) do { int ps_k = (k); uint32_t ps_t = ps_clock(); call; \
                              s_ps.clocks[ps_k] += (uint32_t)(ps_clock() - ps_t); } while (0)
#define PS_COUNT(x)     ((x)++)
#define PS_WHERE(w)     (s_ps_where = (w))
#define PS_IDLE(d)      ((d)->idle_clk && (d)->pc == (d)->idle_pc)

void dsp56k_pathstat(dsp56k_pathstat_t *out, bool clear)
{
    *out = s_ps;
    if (clear) {
        memset(&s_ps, 0, sizeof(s_ps));
    }
}
#else
#define PS_TIME(k, call) do { call; } while (0)
#define PS_COUNT(x)     ((void)0)
#define PS_WHERE(w)     ((void)0)
#endif

static inline int32_t sx24(uint32_t v)
{
    return (int32_t)(v << 8) >> 8;
}

static inline int64_t sx48(uint64_t v)
{
    return (int64_t)(v << 16) >> 16;
}

/* ---- Interrupt sources (bit = vector / 2) ---- */
enum {
    SRC_STACK = 1, SRC_TRACE = 2, SRC_SWI = 3, SRC_IRQA = 4, SRC_IRQB = 5,
    SRC_SSI_RX = 6, SRC_SSI_RXE = 7, SRC_SSI_TX = 8, SRC_SSI_TXE = 9,
    SRC_SCI_RX = 10, SRC_SCI_RXE = 11, SRC_SCI_TX = 12, SRC_SCI_IDLE = 13, SRC_SCI_TIMER = 14,
    SRC_NMI = 15, SRC_HOST_RX = 16, SRC_HOST_TX = 17, SRC_HOST_CMD = 18, SRC_ILLEGAL = 31,
};

/* ---- Peripheral register bits ---- */
#define HCR_HRIE    0x01
#define HCR_HTIE    0x02
#define HCR_HCIE    0x04
#define HSR_HRDF    0x01
#define HSR_HTDE    0x02
#define HSR_HCP     0x04
#define ICR_RREQ    0x01
#define ICR_TREQ    0x02
#define ICR_HF0     0x08
#define ICR_HF1     0x10
#define ICR_HM      0x60
#define ICR_INIT    0x80
#define ISR_RXDF    0x01
#define ISR_TXDE    0x02
#define ISR_TRDY    0x04
#define ISR_HF2     0x08
#define ISR_HF3     0x10
#define ISR_HREQ    0x80
#define CVR_HC      0x80

#define SSI_TE      0x1000
#define SSI_RE      0x2000
#define SSI_TIE     0x4000
#define SSI_RIE     0x8000
#define SSISR_TUE   0x10
#define SSISR_ROE   0x20
#define SSISR_TDE   0x40
#define SSISR_RDF   0x80

#define SCR_TE      0x0200
#define SCR_RE      0x0100
#define SCR_ILIE    0x0400
#define SCR_RIE     0x0800
#define SCR_TIE     0x1000
#define SCR_TMIE    0x2000
#define SSR_TRNE    0x01
#define SSR_TDRE    0x02
#define SSR_RDRF    0x04

static void build_pages(dsp56k_t *d, bool data, bool fetch);
static void build_waits(dsp56k_t *d);
#ifdef DSP56K_JIT
static void jit_run(dsp56k_t *d);
static void jit_flush(dsp56k_t *d);
static void jit_write_p(dsp56k_t *d, uint16_t a, uint32_t v, bool core);
static void jit_core_wrote(dsp56k_t *d, const uint32_t *host);
#endif
static void push(dsp56k_t *d, uint16_t hi, uint16_t lo);
static void loop_end(dsp56k_t *d);
static void host_update(dsp56k_t *d);

/* ======================================================================
 * Memory
 * ====================================================================== */

/* Which page entries the machine's map and OMR give [2.4, 9.6] */
static void build_pages(dsp56k_t *d, bool data, bool fetch)
{
    uint8_t omr = data ? d->omr : d->map_omr;
    int mode = d->omr & 3;
    if (data) {
        for (int s = 0; s < 3; s++) {
            for (unsigned p = 0; p < DSP56K_PAGES; p++) {
                d->rpage[s][p] = d->wpage[s][p] = d->ext[s][p];
            }
        }
        d->rpage[DSP56K_X][0] = d->wpage[DSP56K_X][0] = d->xram;
        d->rpage[DSP56K_Y][0] = d->wpage[DSP56K_Y][0] = d->yram;
        if (omr & DSP56K_DE) {
            d->rpage[DSP56K_X][1] = (uint32_t *)dsp56k_xrom;
            d->rpage[DSP56K_Y][1] = (uint32_t *)dsp56k_yrom;
            d->wpage[DSP56K_X][1] = d->wpage[DSP56K_Y][1] = NULL;      /* (writes dropped: the slow path) */
        }
        d->rpage[DSP56K_X][0xFF] = d->wpage[DSP56K_X][0xFF] = NULL;    /* the on-chip peripherals */
        if (mode != 3) {
            /* (with the translator, writes there go the slow way: they drop
               its blocks, slow_write()) */
            d->wpage[DSP56K_P][0] = d->jit ? NULL : d->pram;
            d->wpage[DSP56K_P][1] = d->jit ? NULL : d->pram + 256;
            d->rpage[DSP56K_P][0] = mode == 1 ? d->boot_page : d->pram;
            d->rpage[DSP56K_P][1] = mode == 1 ? d->boot_page : d->pram + 256;
        }
        d->map_omr = d->omr;
    }
    if (fetch) {
        for (unsigned p = 0; p < DSP56K_PAGES; p++) {
            d->fpage[p] = d->ext[DSP56K_P][p];
        }
        if (mode != 3) {
            d->fpage[0] = mode == 1 ? d->boot_page : d->pram;
            d->fpage[1] = mode == 1 ? d->boot_page : d->pram + 256;
        }
    }
    build_waits(d);
}

/* Wait states of an external access (the BCR's field; I/O: Y:$FFC0-$FFFF) */
static inline unsigned ext_waits(const dsp56k_t *d, int space, uint16_t a)
{
    return (space == DSP56K_Y && a >= 0xFFC0) ? d->ws[3] : d->ws[space];
}

static inline bool internal_page(const dsp56k_t *d, int space, uint16_t a)
{
    if (space == DSP56K_P) {
        return (d->omr & 3) != 3 && a < 0x200;
    }
    return a < 0x100 || (a < 0x200 && (d->omr & DSP56K_DE));
}

/* An X: or Y: data access on port A (X:$FFC0-$FFFF: the peripherals, on-chip) */
static inline bool port_a(const dsp56k_t *d, int space, uint16_t a)
{
    return !internal_page(d, space, a) && !(space == DSP56K_X && a >= 0xFFC0);
}

static uint32_t periph_read(dsp56k_t *d, uint16_t a);
static void periph_write(dsp56k_t *d, uint16_t a, uint32_t v);

static uint32_t slow_read(dsp56k_t *d, int space, uint16_t a)
{
    if (space == DSP56K_X && a >= 0xFFC0) {
        return periph_read(d, a);
    }
    d->cyc += ext_waits(d, space, a);
    uint32_t *p = d->ext[space][a >> 8];
    if (p) {
        return p[a & 255] & W24;
    }
    if (d->bus.read) {
        d->wait = 0;
        uint32_t v = d->bus.read(d->bus.ctx, space, a) & W24;
        d->cyc += d->wait;
        return v;
    }
    return 0;
}

static void slow_write(dsp56k_t *d, int space, uint16_t a, uint32_t v)
{
    if (space == DSP56K_X && a >= 0xFFC0) {
        periph_write(d, a, v);
        return;
    }
#ifdef DSP56K_JIT
    if (space == DSP56K_P && d->jit && (d->map_omr & 3) != 3 && a < 0x200) {
        d->cyc += d->dws[DSP56K_P][a >> 8];             /* (the internal P: RAM: as mem_write()'s page) */
        jit_write_p(d, a, v, true);
        return;
    }
#endif
    if (space != DSP56K_P && a >= 0x100 && a < 0x200 && (d->omr & DSP56K_DE)) {
        return;                                     /* the data ROMs */
    }
    d->cyc += ext_waits(d, space, a);
    uint32_t *p = d->ext[space][a >> 8];
    if (p) {
        p[a & 255] = v & W24;
#ifdef DSP56K_JIT
        if (d->jit) {
            jit_core_wrote(d, &p[a & 255]);             /* (a page of the code memory blocks were made from) */
        }
#endif
    } else if (d->bus.write) {
        d->wait = 0;
        d->bus.write(d->bus.ctx, space, a, v & W24);
        d->cyc += d->wait;
    }
}

/* The wait states by page for the OMR and BCR now (dws, fws, pa: after any
 * change to either, the machine's map or the reset) */
static void build_waits(dsp56k_t *d)
{
    for (int s = 0; s < 3; s++) {
        for (unsigned p = 0; p < DSP56K_PAGES; p++) {
            uint16_t a = (uint16_t)(p << 8);
            d->dws[s][p] = internal_page(d, s, a) ? 0 : (uint8_t)d->ws[s];
            d->pa[s][p] = port_a(d, s, a);
        }
    }
    d->dws[DSP56K_Y][0xFF] = 0xFF;                      /* ($FFC0-$FFFF: the I/O field's) */
    d->pa[DSP56K_X][0xFF] = 2;                          /* ($FFC0-$FFFF: the peripherals, on-chip) */
    for (unsigned p = 0; p < DSP56K_PAGES; p++) {
        d->fws[p] = ((d->omr & 3) != 3 && p < 2) ? 0 : d->ws[2];
    }
#ifdef DSP56K_JIT
    if (d->jit) {
        jit_flush(d);                                   /* (its blocks have the old waits and pages) */
    }
#endif
}

/* A mapped page's wait states (Y:$FFC0-$FFFF: the I/O field) */
static inline void page_waits(dsp56k_t *d, int space, uint16_t a)
{
    unsigned w = d->dws[space][a >> 8];
    if (w) {
        d->cyc += w == 0xFF ? (internal_page(d, space, a) ? 0 : ext_waits(d, space, a)) : w;
    }
}

static inline bool on_port_a(const dsp56k_t *d, int space, uint16_t a)
{
    unsigned v = d->pa[space][a >> 8];
    return v == 2 ? a < 0xFFC0 : v;
}

static inline uint32_t mem_read(dsp56k_t *d, int space, uint16_t a)
{
    uint32_t *p = d->rpage[space][a >> 8];
    if (p) {
        page_waits(d, space, a);
        return p[a & 255];
    }
    return slow_read(d, space, a);
}

static inline void mem_write(dsp56k_t *d, int space, uint16_t a, uint32_t v)
{
    uint32_t *p = d->wpage[space][a >> 8];
    if (p) {
        page_waits(d, space, a);
        p[a & 255] = v & W24;
        return;
    }
    slow_write(d, space, a, v);
}

/* mem_write() always inline (the decoded forms': GCC called it from them) */
static inline __attribute__((always_inline)) void mem_write_q(dsp56k_t *d, int space, uint16_t a, uint32_t v)
{
    uint32_t *p = d->wpage[space][a >> 8];
    if (p) {
        page_waits(d, space, a);
        p[a & 255] = v & W24;
        return;
    }
    slow_write(d, space, a, v);
}

static inline uint32_t fetch(dsp56k_t *d, uint16_t a)
{
    uint32_t *p = d->fpage[a >> 8];
    if (p) {
        d->cyc += d->fws[a >> 8];                       /* [FM A.8] note 3: fetches that wait */
        return p[a & 255];
    }
    return slow_read(d, DSP56K_P, a);
}

uint32_t dsp56k_peek(const dsp56k_t *d, int space, uint16_t a)
{
    const uint32_t *p = space == DSP56K_P ? d->fpage[a >> 8] : d->rpage[space][a >> 8];
    if (p) {
        return p[a & 255] & W24;
    }
    if (space == DSP56K_X && a >= 0xFFC0) {
        return 0;
    }
    p = d->ext[space][a >> 8];
    return p ? p[a & 255] & W24 : 0;
}

void dsp56k_poke(dsp56k_t *d, int space, uint16_t a, uint32_t v)
{
#ifdef DSP56K_JIT
    if (space == DSP56K_P && d->jit && (d->map_omr & 3) != 3 && a < 0x200) {
        jit_write_p(d, a, v, false);
        return;
    }
#endif
    uint32_t *p = d->wpage[space][a >> 8];
    if (!p && !(space == DSP56K_X && a >= 0xFFC0)) {
        p = d->ext[space][a >> 8];
    }
    if (p) {
        p[a & 255] = v & W24;
        dsp56k_wrote(d, &p[a & 255], 1);
    }
}

void dsp56k_code_memory(dsp56k_t *d, uint32_t *host, uint32_t words)
{
    d->code_mem = host;
    d->code_words = host ? (words < 65536 ? words : 65536) : 0;
#ifdef DSP56K_JIT
    if (d->jit) {
        jit_flush(d);                                   /* (its pages decided again) */
    }
#endif
}

#ifndef DSP56K_JIT
void dsp56k_wrote_code(dsp56k_t *d, const uint32_t *host, uint32_t words)
{
    (void)d;
    (void)host;
    (void)words;
}
#endif

void dsp56k_map(dsp56k_t *d, int space, uint32_t addr, uint32_t words, uint32_t *host)
{
    for (uint32_t i = 0; i < words; i += DSP56K_PAGE_WORDS) {
        uint32_t p = (addr + i) >> DSP56K_PAGE_SHIFT;
        if (p < DSP56K_PAGES) {
            d->ext[space][p] = host ? host + i : NULL;
        }
    }
    build_pages(d, true, true);
}

/* ======================================================================
 * Data ALU [3]
 * ====================================================================== */

static inline int64_t acc(const dsp56k_t *d, int b)
{
    return b ? d->b.v : d->a.v;
}

static inline void acc_set(dsp56k_t *d, int b, int64_t s)
{
    s &= ~(int64_t)0xFF;
    if (b) {
        d->b.v = s;
    } else {
        d->a.v = s;
    }
}

void dsp56k_set_acc(dsp56k_t *d, int which, int64_t v56)
{
    acc_set(d, which, (int64_t)((uint64_t)v56 << 8));
}

/* The scaling mode's bit positions (in s): the 24-bit word read starts at
 * bit w [3.5, 3.6] (E's and U's: e_bit32() below) */
static inline int w_bit(const dsp56k_t *d) { return d->scale == 1 ? 33 : d->scale == 2 ? 31 : 32; }
/* the rounding position (p) in s: 23 + 8, 24 + 8, 22 + 8 */
static inline int r_bit(const dsp56k_t *d) { return d->scale == 1 ? 32 : d->scale == 2 ? 30 : 31; }

/* (the extension's bits, 54 and up, all in the high word: 32-bit arithmetic
 * on RV32, where a 64-bit shift by a variable is a branch and a loop) */
static inline int e_bit32(const dsp56k_t *d)
{
    unsigned sc = d->scale;                             /* (0 none, 1 down, 2 up: 55, 56, 54) */
    return 23 + (int)(sc & 1) - (int)(sc >> 1);
}

static inline bool ext_in_use(const dsp56k_t *d, int64_t s)
{
    int32_t t = (int32_t)((uint64_t)s >> 32) >> e_bit32(d);
    return (uint32_t)(t + 1) > 1u;
}

/* E U N Z from a result; V and C as given (-1: unchanged); L |= V */
static inline void flags_eunz(dsp56k_t *d, int64_t s)
{
    uint32_t hi = (uint32_t)((uint64_t)s >> 32), lo = (uint32_t)s;
    int e = e_bit32(d);                                 /* (U: bits u + 1 = e and u = e - 1) */
    int32_t t = (int32_t)hi >> e;
    uint16_t f = (uint32_t)(t + 1) > 1u ? DSP56K_E : 0;
    if (!(((hi >> e) ^ (hi >> (e - 1))) & 1)) {
        f |= DSP56K_U;
    }
    if ((int32_t)hi < 0) {
        f |= DSP56K_N;
    }
    if (!(hi | lo)) {
        f |= DSP56K_Z;
    }
    d->sr = (uint16_t)((d->sr & ~(DSP56K_E | DSP56K_U | DSP56K_N | DSP56K_Z)) | f);
}

static inline void flag_v(dsp56k_t *d, bool v)
{
    d->sr = (uint16_t)((d->sr & ~DSP56K_V) | (v ? DSP56K_V | DSP56K_L : 0));
}

static inline void flag_c(dsp56k_t *d, bool c)
{
    d->sr = (uint16_t)((d->sr & ~DSP56K_C) | (c ? DSP56K_C : 0));
}

/* Reading A or B onto a data bus: scaled, limited [3.5] */
static uint32_t acc_read24(dsp56k_t *d, int b)
{
    int64_t s = acc(d, b);
    if (ext_in_use(d, s)) {
        d->sr |= DSP56K_L;
        return s < 0 ? 0x800000u : 0x7FFFFFu;
    }
    uint32_t hi = (uint32_t)((uint64_t)s >> 32);
    switch (d->scale) {                                 /* (the word from bit 32, 33 or 31) */
    case 1: return (hi >> 1) & W24;
    case 2: return (hi << 1 | (uint32_t)s >> 31) & W24;
    default: return hi & W24;
    }
}

static uint64_t acc_read48(dsp56k_t *d, int b)
{
    int64_t s = acc(d, b);
    if (ext_in_use(d, s)) {
        d->sr |= DSP56K_L;
        return s < 0 ? 0x800000000000ull : 0x7FFFFFFFFFFFull;
    }
    return (uint64_t)(s >> (w_bit(d) - 24)) & W48;
}

/* A 24-bit register at bits 47-24 (sign-extended), X/Y as 48 bits */
static inline int64_t align24(int32_t r)
{
    return (int64_t)r << 32;
}

static inline int64_t align48(int32_t hi, int32_t lo)
{
    return (int64_t)((uint64_t)(int64_t)hi << 32 | (uint64_t)((uint32_t)lo & W24) << 8);
}

/* s = a + b, its C and V */
static inline int64_t add56(int64_t a, int64_t b, bool *c, bool *v)
{
    uint64_t r = (uint64_t)a + (uint64_t)b;
    *c = r < (uint64_t)a;
    *v = (~(a ^ b) & (a ^ (int64_t)r)) < 0;
    return (int64_t)r;
}

static inline int64_t sub56(int64_t a, int64_t b, bool *c, bool *v)
{
    uint64_t r = (uint64_t)a - (uint64_t)b;
    *c = (uint64_t)a < (uint64_t)b;
    *v = ((a ^ b) & (a ^ (int64_t)r)) < 0;
    return (int64_t)r;
}

/* Convergent rounding at the scaling mode's position [3.4]; V if it
 * overflowed */
static int64_t round56(const dsp56k_t *d, int64_t s, bool *v)
{
    int p = r_bit(d);
    uint64_t one = 1ull << p, low = (2ull << p) - 1;
    uint64_t r = (uint64_t)s + one;
    *v = (~(s ^ (int64_t)one) & (s ^ (int64_t)r)) < 0;
    if ((r & low) == 0) {
        r &= ~(2ull << p);
    }
    return (int64_t)(r & ~low);
}

/* The multiplier pairs QQQ [4.1] */
static inline void qqq(const dsp56k_t *d, unsigned q, int32_t *s1, int32_t *s2)
{
    switch (q & 7) {
    case 0: *s1 = d->x0; *s2 = d->x0; break;
    case 1: *s1 = d->y0; *s2 = d->y0; break;
    case 2: *s1 = d->x1; *s2 = d->x0; break;
    case 3: *s1 = d->y1; *s2 = d->y0; break;
    case 4: *s1 = d->x0; *s2 = d->y1; break;
    case 5: *s1 = d->y0; *s2 = d->x0; break;
    case 6: *s1 = d->x1; *s2 = d->y0; break;
    default: *s1 = d->y1; *s2 = d->x1; break;
    }
}

/* The ALU's source for JJJ (the non-multiply table) */
static inline int64_t alu_src(const dsp56k_t *d, unsigned jjj, int db)
{
    switch (jjj) {
    case 0: case 1: return acc(d, !db);                 /* the other accumulator */
    case 2: return align48(d->x1, d->x0);
    case 3: return align48(d->y1, d->y0);
    case 4: return align24(d->x0);
    case 5: return align24(d->y0);
    case 6: return align24(d->x1);
    default: return align24(d->y1);
    }
}

static inline int64_t abs56(int64_t s)
{
    return s < 0 ? (int64_t)(0 - (uint64_t)s) : s;
}

/* CMPM: |D| - |S| with the magnitudes exact (|-1.0 x 2^8| = 2^63 is no
 * overflow; SIM56000): V only for 2^63 - 0 */
static inline int64_t cmpm56(int64_t dv, int64_t s, bool *c, bool *v)
{
    uint64_t ad = (uint64_t)abs56(dv), as = (uint64_t)abs56(s);
    *c = ad < as;
    *v = ad == 1ull << 63 && as == 0;
    return (int64_t)(ad - as);
}

/* The 24-bit logical operations on D1 (bits 47-24): N from bit 47, Z from
 * D1, V cleared */
static void logic_flags(dsp56k_t *d, uint32_t d1)
{
    d->sr = (uint16_t)(d->sr & ~(DSP56K_N | DSP56K_Z | DSP56K_V));
    if (d1 & 0x800000) {
        d->sr |= DSP56K_N;
    }
    if (!(d1 & W24)) {
        d->sr |= DSP56K_Z;
    }
}

static inline uint32_t acc1(int64_t s)
{
    return (uint32_t)(s >> 32) & W24;
}

static inline int64_t with_acc1(int64_t s, uint32_t d1)
{
    return (int64_t)(((uint64_t)s & ~(0xFFFFFFull << 32)) | (uint64_t)(d1 & W24) << 32);
}

/* One data ALU operation (the low byte of a parallel-move instruction).
 * False for a reserved code */
static __attribute__((noinline)) bool alu(dsp56k_t *d, unsigned op)
{
    int db = (op >> 3) & 1;
    int64_t dv = acc(d, db), r;
    bool c, v;
    if (op & 0x80) {                                    /* multiply: 1QQQ dkkk [4.3] */
        int32_t s1, s2;
        qqq(d, (op >> 4) & 7, &s1, &s2);
        int64_t p = (int64_t)s1 * s2 * 512;             /* the fractional product, shifted 8 */
        if (op & 4) {
            p = (int64_t)(0 - (uint64_t)p);
        }
        bool vr = false;
        if (op & 2) {                                   /* MAC */
            r = add56(dv, p, &c, &v);
        } else {
            r = p;
            v = false;
        }
        if (op & 1) {                                   /* rounded */
            r = round56(d, r, &vr);
        }
        acc_set(d, db, r);
        flags_eunz(d, r);
        if (op & 2) {
            flag_v(d, v || vr);
        } else {
            d->sr = (uint16_t)(d->sr & ~DSP56K_V);      /* MPY: V cleared, L unchanged [3.2] */
        }
        return true;
    }
    unsigned jjj = (op >> 4) & 7, kkk = op & 7;
    if (jjj == 0 || jjj == 1) {
        int64_t s = acc(d, !db);
        switch ((jjj << 3) | kkk) {
        case 0x00:                                      /* MOVE (no ALU operation) */
            if (db) {
                return false;                           /* ($08: reserved) */
            }
            return true;
        case 0x01:                                      /* TFR B,A */
            acc_set(d, db, s);
            return true;
        case 0x02:                                      /* ADDR B,A: D/2 + S */
            r = add56((dv >> 1) & ~(int64_t)0xFF, s, &c, &v);
            break;
        case 0x03:                                      /* TST */
            flags_eunz(d, dv);
            d->sr = (uint16_t)(d->sr & ~DSP56K_V);
            return true;
        case 0x05:                                      /* CMP B,A */
            r = sub56(dv, s, &c, &v);
            flags_eunz(d, r);
            flag_v(d, v);
            flag_c(d, c);
            return true;
        case 0x06:                                      /* SUBR: D/2 - S */
            r = sub56((dv >> 1) & ~(int64_t)0xFF, s, &c, &v);
            break;
        case 0x07:                                      /* CMPM */
            r = cmpm56(dv, s, &c, &v);
            flags_eunz(d, r);
            flag_v(d, v);
            flag_c(d, c);
            return true;
        case 0x08:                                      /* ADD B,A */
            r = add56(dv, s, &c, &v);
            break;
        case 0x09: {                                    /* RND */
            r = round56(d, dv, &v);
            acc_set(d, db, r);
            flags_eunz(d, r);
            flag_v(d, v);
            return true;
        }
        case 0x0A: {                                    /* ADDL: 2D + S */
            bool vs = ((dv ^ (dv << 1)) < 0);
            r = add56((int64_t)((uint64_t)dv << 1), s, &c, &v);
            v = v || vs;
            break;
        }
        case 0x0B:                                      /* CLR */
            acc_set(d, db, 0);
            d->sr = (uint16_t)((d->sr & ~(DSP56K_E | DSP56K_N | DSP56K_V)) | DSP56K_U | DSP56K_Z);
            return true;
        case 0x0C:                                      /* SUB B,A */
            r = sub56(dv, s, &c, &v);
            break;
        case 0x0E: {                                    /* SUBL: 2D - S */
            bool vs = ((dv ^ (dv << 1)) < 0);
            r = sub56((int64_t)((uint64_t)dv << 1), s, &c, &v);
            v = v || vs;
            break;
        }
        case 0x0F: {                                    /* NOT D1 */
            uint32_t d1 = ~acc1(dv) & W24;
            acc_set(d, db, with_acc1(dv, d1));
            logic_flags(d, d1);
            return true;
        }
        default:                                        /* $04, $0D (reserved) */
            return false;
        }
        acc_set(d, db, r);
        flags_eunz(d, r);
        flag_v(d, v);
        flag_c(d, c);
        return true;
    }
    if (jjj == 2 || jjj == 3) {                         /* X or Y (48 bits), or one-operand ops */
        int64_t s = alu_src(d, jjj, db);
        switch (kkk) {
        case 0:                                         /* ADD X,D */
            r = add56(dv, s, &c, &v);
            break;
        case 1: {                                       /* ADC: D + S + C */
            bool c1, c2, v1, v2;
            int64_t t = add56(dv, s, &c1, &v1);
            r = add56(t, (d->sr & DSP56K_C) ? 0x100 : 0, &c2, &v2);
            c = c1 || c2;
            v = (~(dv ^ s) & (dv ^ r)) < 0;
            break;
        }
        case 2:
            if (jjj == 2) {                             /* ASR */
                c = (dv >> 8) & 1;
                r = (dv >> 1) & ~(int64_t)0xFF;
                acc_set(d, db, r);
                flags_eunz(d, r);
                d->sr = (uint16_t)(d->sr & ~DSP56K_V);
                flag_c(d, c);
                return true;
            } else {                                    /* ASL */
                c = dv < 0;
                v = (dv ^ (dv << 1)) < 0;
                r = (int64_t)((uint64_t)dv << 1);
                acc_set(d, db, r);
                flags_eunz(d, r);
                flag_v(d, v);
                flag_c(d, c);
                return true;
            }
        case 3: {
            uint32_t d1 = acc1(dv), nd;
            if (jjj == 2) {                             /* LSR */
                c = d1 & 1;
                nd = d1 >> 1;
            } else {                                    /* LSL */
                c = (d1 >> 23) & 1;
                nd = (d1 << 1) & W24;
            }
            acc_set(d, db, with_acc1(dv, nd));
            logic_flags(d, nd);
            flag_c(d, c);
            return true;
        }
        case 4:                                         /* SUB X,D */
            r = sub56(dv, s, &c, &v);
            break;
        case 5: {                                       /* SBC: D - S - C */
            bool c1, c2, v1, v2;
            int64_t t = sub56(dv, s, &c1, &v1);
            r = sub56(t, (d->sr & DSP56K_C) ? 0x100 : 0, &c2, &v2);
            c = c1 || c2;
            v = ((dv ^ s) & (dv ^ r)) < 0;
            break;
        }
        case 6:
            if (jjj == 2) {                             /* ABS */
                r = abs56(dv);
                v = dv < 0 && r < 0;                    /* (the most negative value: unchanged, V) */
            } else {                                    /* NEG */
                r = (int64_t)(0 - (uint64_t)dv);
                v = dv != 0 && r == dv;
            }
            acc_set(d, db, r);
            flags_eunz(d, r);
            flag_v(d, v);
            return true;
        default: {                                      /* ROR / ROL */
            uint32_t d1 = acc1(dv), nd;
            unsigned cin = (d->sr & DSP56K_C) ? 1 : 0;
            if (jjj == 2) {
                c = d1 & 1;
                nd = (d1 >> 1) | (cin << 23);
            } else {
                c = (d1 >> 23) & 1;
                nd = ((d1 << 1) | cin) & W24;
            }
            acc_set(d, db, with_acc1(dv, nd));
            logic_flags(d, nd);
            flag_c(d, c);
            return true;
        }
        }
        acc_set(d, db, r);
        flags_eunz(d, r);
        flag_v(d, v);
        flag_c(d, c);
        return true;
    }
    /* jjj 4-7: X0 Y0 X1 Y1 as the source */
    int32_t reg = jjj == 4 ? d->x0 : jjj == 5 ? d->y0 : jjj == 6 ? d->x1 : d->y1;
    int64_t s = align24(reg);
    switch (kkk) {
    case 0:                                             /* ADD */
        r = add56(dv, s, &c, &v);
        break;
    case 1:                                             /* TFR */
        acc_set(d, db, s);
        return true;
    case 2: case 3: case 6: {                           /* OR, EOR, AND */
        uint32_t d1 = acc1(dv), sv = (uint32_t)reg & W24;
        d1 = kkk == 2 ? (d1 | sv) : kkk == 3 ? (d1 ^ sv) : (d1 & sv);
        acc_set(d, db, with_acc1(dv, d1));
        logic_flags(d, d1);
        return true;
    }
    case 4:                                             /* SUB */
        r = sub56(dv, s, &c, &v);
        break;
    case 5:                                             /* CMP */
        r = sub56(dv, s, &c, &v);
        flags_eunz(d, r);
        flag_v(d, v);
        flag_c(d, c);
        return true;
    default:                                            /* CMPM */
        r = cmpm56(dv, s, &c, &v);
        flags_eunz(d, r);
        flag_v(d, v);
        flag_c(d, c);
        return true;
    }
    acc_set(d, db, r);
    flags_eunz(d, r);
    flag_v(d, v);
    flag_c(d, c);
    return true;
}


/* The condition codes CCCC [3.6] */
static bool cond(const dsp56k_t *d, unsigned cc)
{
    unsigned sr = d->sr;
    bool c = sr & DSP56K_C, v = (sr & DSP56K_V) != 0, z = (sr & DSP56K_Z) != 0, n = (sr & DSP56K_N) != 0;
    bool u = (sr & DSP56K_U) != 0, e = (sr & DSP56K_E) != 0, l = (sr & DSP56K_L) != 0;
    bool t;
    switch (cc & 7) {
    case 0: t = !c; break;
    case 1: t = !(n ^ v); break;
    case 2: t = !z; break;
    case 3: t = !n; break;
    case 4: t = !(z || (!u && !e)); break;
    case 5: t = !e; break;
    case 6: t = !l; break;
    default: t = !(z || (n ^ v)); break;
    }
    return (cc & 8) ? !t : t;
}

/* ======================================================================
 * AGU [2.2]
 * ====================================================================== */

static inline uint16_t rev16(uint16_t v)
{
    v = (uint16_t)(((v >> 1) & 0x5555) | ((v & 0x5555) << 1));
    v = (uint16_t)(((v >> 2) & 0x3333) | ((v & 0x3333) << 2));
    v = (uint16_t)(((v >> 4) & 0x0F0F) | ((v & 0x0F0F) << 4));
    return (uint16_t)((v >> 8) | (v << 8));
}

/* Rn updated by v (1 or Nn), added or (minus) subtracted, by Mn's arithmetic
 * [FM 4.4.2]: $FFFF linear, 0 reverse carry, anything else modulo Mn + 1
 * ($8000-$FFFE reserved: as SIM56000, plain modulo). Modulo: the offset
 * adder's sum Rn + v (or Rn + ~v + 1), the modulo adder's that -M or +M;
 * which one comes out is decided by the k low bits (2^k > Mn): an increment
 * (v added, Nn signed >= 0) wraps when they sum past Mn, a decrement when
 * they don't carry out. Within the buffer and |Nn| <= M that is the manual's
 * modulo; it also gives its R0=6 M0=5 N0=0 (R0)+N0 -> 0, the jump of Nn = P x
 * 2^k (P > 0) to the next block, and SIM56000's result for each of 6400
 * random Rn, Nn, Mn (the "unpredictable" |Nn| > M too) */
static inline __attribute__((always_inline)) uint16_t agu_update(const dsp56k_t *d, int rn, uint16_t v, bool minus)
{
    uint16_t m = d->m[rn], r = d->r[rn];
    if (m == 0xFFFF) {
        return (uint16_t)(minus ? r - v : r + v);
    }
    if (m == 0) {                                       /* reverse carry */
        return rev16((uint16_t)(minus ? rev16(r) - rev16(v) : rev16(r) + rev16(v)));
    }
    uint32_t mask = m;                                  /* 2^k - 1 >= Mn: no clz on the P4 (a ROM call) */
    mask |= mask >> 1; mask |= mask >> 2; mask |= mask >> 4; mask |= mask >> 8;
    uint32_t size = mask + 1, M = (uint32_t)m + 1;
    uint32_t low = (r & mask) + (minus ? ((~v & mask) + 1) : (v & mask));
    bool dec = minus ? (int16_t)v >= 0 : (int16_t)v < 0;
    uint32_t t = (uint32_t)r + (minus ? (uint32_t)-v : v);
    if (!dec && low > m) {
        t -= M;
    } else if (dec && low < size) {
        t += M;
    }
    return (uint16_t)t;
}

/* An effective address MMMRRR (not 110: absolute/immediate, the caller's)
 * with Rn's update [2.2]; extra clocks in *cyc */
static inline __attribute__((always_inline)) uint16_t ea_addr(dsp56k_t *d, unsigned mmmrrr)
{
    unsigned mmm = (mmmrrr >> 3) & 7, rn = mmmrrr & 7;
    uint16_t a = d->r[rn];
    switch (mmm) {
    case 0: d->r[rn] = agu_update(d, (int)rn, d->n[rn], true); break;
    case 1: d->r[rn] = agu_update(d, (int)rn, d->n[rn], false); break;
    case 2: d->r[rn] = agu_update(d, (int)rn, 1, true); break;
    case 3: d->r[rn] = agu_update(d, (int)rn, 1, false); break;
    case 4: break;
    case 5: a = agu_update(d, (int)rn, d->n[rn], false); d->cyc += 2; break;
    case 7: d->r[rn] = agu_update(d, (int)rn, 1, true); a = d->r[rn]; d->cyc += 2; break;
    default: break;
    }
    return a;
}

/* An XY move's MM (00 (Rn), 01 (Rn)+Nn, 10 (Rn)-, 11 (Rn)+) */
static inline __attribute__((always_inline)) uint16_t xy_addr(dsp56k_t *d, unsigned mm, unsigned rn)
{
    static const uint8_t to_mmm[4] = { 4, 1, 2, 3 };
    return ea_addr(d, (unsigned)to_mmm[mm & 3] << 3 | rn);
}

/* ======================================================================
 * Registers by code [4.1]: the 6-bit codes (the 5-bit ones are the same
 * numbers below $20)
 * ====================================================================== */

static uint16_t stack_pop_ssh(dsp56k_t *d);
static void stack_push_ssh(dsp56k_t *d, uint16_t v);
static void set_sr(dsp56k_t *d, uint16_t v);
static void set_omr(dsp56k_t *d, uint8_t v);

static bool reg_valid(unsigned code)
{
    return (code >= 0x04 && code < 0x28) || (code >= 0x39 && code <= 0x3F);
}

/* A register's value on a data bus (24 bits; A and B limited) */
static uint32_t reg_read(dsp56k_t *d, unsigned code)
{
    switch (code) {
    case 0x04: return (uint32_t)d->x0 & W24;
    case 0x05: return (uint32_t)d->x1 & W24;
    case 0x06: return (uint32_t)d->y0 & W24;
    case 0x07: return (uint32_t)d->y1 & W24;
    case 0x08: return (uint32_t)(d->a.v >> 8) & W24;
    case 0x09: return (uint32_t)(d->b.v >> 8) & W24;
    case 0x0A: return (uint32_t)(d->a.v >> 56) & W24;   /* A2 sign-extended onto the bus */
    case 0x0B: return (uint32_t)(d->b.v >> 56) & W24;
    case 0x0C: return acc1(d->a.v);
    case 0x0D: return acc1(d->b.v);
    case 0x0E: return acc_read24(d, 0);
    case 0x0F: return acc_read24(d, 1);
    case 0x39: return d->sr & DSP56K_SR_MASK;
    case 0x3A: return d->omr & DSP56K_OMR_MASK;
    case 0x3B: return d->sp & 0x3F;
    case 0x3C: return stack_pop_ssh(d);
    case 0x3D: return d->ssl[d->sp & 15];
    case 0x3E: return d->la;
    case 0x3F: return d->lc;
    default:
        if (code >= 0x10 && code < 0x18) {
            return d->r[code & 7];
        }
        if (code >= 0x18 && code < 0x20) {
            return d->n[code & 7];
        }
        if (code >= 0x20 && code < 0x28) {
            return d->m[code & 7];
        }
        return 0;
    }
}


static void reg_write(dsp56k_t *d, unsigned code, uint32_t v)
{
    v &= W24;
    switch (code) {
    case 0x04: d->x0 = sx24(v); break;
    case 0x05: d->x1 = sx24(v); break;
    case 0x06: d->y0 = sx24(v); break;
    case 0x07: d->y1 = sx24(v); break;
    case 0x08: d->a.v = (int64_t)(((uint64_t)d->a.v & ~(0xFFFFFFull << 8)) | (uint64_t)v << 8); break;
    case 0x09: d->b.v = (int64_t)(((uint64_t)d->b.v & ~(0xFFFFFFull << 8)) | (uint64_t)v << 8); break;
    case 0x0A: d->a.v = (int64_t)(((uint64_t)d->a.v & ~(0xFFull << 56)) | (uint64_t)(v & 0xFF) << 56); break;
    case 0x0B: d->b.v = (int64_t)(((uint64_t)d->b.v & ~(0xFFull << 56)) | (uint64_t)(v & 0xFF) << 56); break;
    case 0x0C: d->a.v = with_acc1(d->a.v, v); break;
    case 0x0D: d->b.v = with_acc1(d->b.v, v); break;
    case 0x0E: d->a.v = align24(sx24(v)); break;
    case 0x0F: d->b.v = align24(sx24(v)); break;
    case 0x39: set_sr(d, (uint16_t)v); break;
    case 0x3A: set_omr(d, (uint8_t)v); break;
    case 0x3B: d->sp = (uint8_t)(v & 0x3F); break;
    case 0x3C: stack_push_ssh(d, (uint16_t)v); break;
    case 0x3D:
        if (d->sp & 15) {
            d->ssl[d->sp & 15] = (uint16_t)v;           /* (location 0: none) */
        }
        break;
    case 0x3E: d->la = (uint16_t)v; break;
    case 0x3F: d->lc = (uint16_t)v; break;
    default:
        if (code >= 0x10 && code < 0x18) {
            d->r[code & 7] = (uint16_t)v;
        } else if (code >= 0x18 && code < 0x20) {
            d->n[code & 7] = (uint16_t)v;
        } else if (code >= 0x20 && code < 0x28) {
            d->m[code & 7] = (uint16_t)v;
        }
        break;
    }
}


/* The data ALU's registers take a short immediate (I: moves) as a
 * fraction in the MS byte; the others as an integer [4.2] */
static inline bool fraction_reg(unsigned code)
{
    return (code >= 0x04 && code <= 0x07) || code == 0x0E || code == 0x0F;
}

static void set_sr(dsp56k_t *d, uint16_t v)
{
    d->attn = true;                                     /* (the mask, trace) */
    d->sr = v & DSP56K_SR_MASK;
    d->scale = (uint8_t)((d->sr >> 10) & 3);
    if (d->scale == 3) {
        d->scale = 0;                                   /* (reserved: as no scaling) */
    }
}

static void set_omr(dsp56k_t *d, uint8_t v)
{
    v &= DSP56K_OMR_MASK;
    if (v != d->omr) {
        d->attn = true;
        d->omr = v;
        build_waits(d);                                 /* (the waits by the OMR now, the map later) */
        /* The map: data from the next instruction on, as Motorola's SIM56000
         * has it (UM 8.1.1 case 1 asks for a NOP before the new map's data
         * accesses, and the core made the next one see the old map: the
         * Falcon's Sexy Eyes reads the sine ROM right after ORI #4,OMR, got
         * the RAM's 0 for cos Y, and its eyes came out edge-on; Hatari and
         * SIM56000 switch at once), fetches three on [5 (2)] */
        d->omr_data_delay = 1;
        d->omr_fetch_delay = 3;
    }
}

/* ======================================================================
 * The system stack [2.3]
 * ====================================================================== */

static void stack_error(dsp56k_t *d, bool underflow)
{
    if (!(d->sp & DSP56K_SP_SE)) {
        d->pending |= 1u << SRC_STACK;
        d->attn = true;
        d->sp |= DSP56K_SP_SE;
        if (underflow) {
            d->sp |= DSP56K_SP_UF;
        }
    }
}

/* Location 0 "is not implemented in hardware" [UM 6.4.7.1]: what an overflow
 * pushes there is lost, it reads 0 (SIM56000 the same) */
static void push(dsp56k_t *d, uint16_t hi, uint16_t lo)
{
    unsigned p = (d->sp + 1) & 15;
    if (p == 0) {
        stack_error(d, false);
    }
    d->sp = (uint8_t)((d->sp & 0x30) | p);
    if (p) {
        d->ssh[p] = hi;
        d->ssl[p] = lo;
    }
}

static void pull(dsp56k_t *d)
{
    unsigned p = d->sp & 15;
    if (p == 0) {
        stack_error(d, true);
    }
    d->sp = (uint8_t)((d->sp & 0x30) | ((p - 1) & 15));
}

static uint16_t stack_pop_ssh(dsp56k_t *d)
{
    uint16_t v = d->ssh[d->sp & 15];
    pull(d);
    return v;
}

static void stack_push_ssh(dsp56k_t *d, uint16_t v)
{
    unsigned p = (d->sp + 1) & 15;
    if (p == 0) {
        stack_error(d, false);
    }
    d->sp = (uint8_t)((d->sp & 0x30) | p);
    if (p) {
        d->ssh[p] = v;
    }
}

/* ======================================================================
 * Parallel moves [4.2]: sources read first, the ALU, then the writes
 * ====================================================================== */

typedef struct {
    int n;
    struct { uint8_t kind, code; int8_t space; uint16_t addr; uint32_t v; } w[2];
} moves_t;

enum { MW_REG, MW_MEM, MW_L, MW_LACC };

static inline void mv_reg(moves_t *m, unsigned code, uint32_t v)
{
    m->w[m->n].kind = MW_REG;
    m->w[m->n].code = (uint8_t)code;
    m->w[m->n++].v = v;
}

static inline void mv_mem(moves_t *m, int space, uint16_t a, uint32_t v)
{
    m->w[m->n].kind = MW_MEM;
    m->w[m->n].space = (int8_t)space;
    m->w[m->n].addr = a;
    m->w[m->n++].v = v;
}

/* The L: registers LLL [4.1]: read as two words (hi, lo) */
static void l_read(dsp56k_t *d, unsigned lll, uint32_t *hi, uint32_t *lo)
{
    uint64_t v;
    switch (lll & 7) {
    case 0: *hi = acc1(d->a.v); *lo = (uint32_t)(d->a.v >> 8) & W24; return;
    case 1: *hi = acc1(d->b.v); *lo = (uint32_t)(d->b.v >> 8) & W24; return;
    case 2: *hi = (uint32_t)d->x1 & W24; *lo = (uint32_t)d->x0 & W24; return;
    case 3: *hi = (uint32_t)d->y1 & W24; *lo = (uint32_t)d->y0 & W24; return;
    case 4: v = acc_read48(d, 0); *hi = (uint32_t)(v >> 24) & W24; *lo = (uint32_t)v & W24; return;
    case 5: v = acc_read48(d, 1); *hi = (uint32_t)(v >> 24) & W24; *lo = (uint32_t)v & W24; return;
    case 6: *hi = acc_read24(d, 0); *lo = acc_read24(d, 1); return;
    default: *hi = acc_read24(d, 1); *lo = acc_read24(d, 0); return;
    }
}

static void l_write(dsp56k_t *d, unsigned lll, uint32_t hi, uint32_t lo)
{
    uint64_t v48 = (uint64_t)(hi & W24) << 24 | (lo & W24);
    switch (lll & 7) {
    case 0: d->a.v = (int64_t)(((uint64_t)d->a.v & ~(W48 << 8)) | v48 << 8); return;
    case 1: d->b.v = (int64_t)(((uint64_t)d->b.v & ~(W48 << 8)) | v48 << 8); return;
    case 2: d->x1 = sx24(hi); d->x0 = sx24(lo); return;
    case 3: d->y1 = sx24(hi); d->y0 = sx24(lo); return;
    case 4: d->a.v = sx48(v48) << 8; return;
    case 5: d->b.v = sx48(v48) << 8; return;
    case 6: d->a.v = align24(sx24(hi)); d->b.v = align24(sx24(lo)); return;
    default: d->b.v = align24(sx24(hi)); d->a.v = align24(sx24(lo)); return;
    }
}

static void moves_commit(dsp56k_t *d, const moves_t *m)
{
    for (int i = 0; i < m->n; i++) {
        if (m->w[i].kind == MW_REG) {
            reg_write(d, m->w[i].code, m->w[i].v);
        } else if (m->w[i].kind == MW_MEM) {
            mem_write(d, m->w[i].space, m->w[i].addr, m->w[i].v);
        }
    }
}

/* An extension word (absolute address or immediate data) at PC */
static inline uint32_t ext_word(dsp56k_t *d)
{
    uint32_t v = fetch(d, d->pc);
    d->pc++;
    d->cyc += 2;
    return v;
}

/* MMMRRR 110rrr other than 110000 (absolute) and 110100 (immediate): reserved
 * [FM Table A-3] (SIM56000 refuses them) */
static inline bool ea_reserved(unsigned mmmrrr)
{
    return (mmmrrr >> 3) == 6 && (mmmrrr & 3);
}

/* X:/Y:/L: with MMMRRR: the address (absolute: the extension word); true
 * with *imm for the immediate form */
static inline __attribute__((always_inline)) uint16_t move_ea(dsp56k_t *d, unsigned mmmrrr, bool *imm, uint32_t *immv)
{
    *imm = false;
    if ((mmmrrr >> 3) == 6) {
        uint32_t e = ext_word(d);
        if (mmmrrr & 4) {
            *imm = true;
            *immv = e;
            return 0;
        }
        return (uint16_t)e;
    }
    return ea_addr(d, mmmrrr);
}

/* The parallel move of a word with bits 23-20 != 0 (or the class II forms
 * 0000 100x); false for a reserved encoding */
static bool parallel_move(dsp56k_t *d, uint32_t w, moves_t *m)
{
    m->n = 0;
    unsigned top = w >> 20;
    if (top == 0) {                                     /* class II: 0000 100d x0MM MRRR */
        int db = (w >> 16) & 1;
        unsigned ea = (w >> 8) & 0x3F;
        if ((ea >> 3) == 6) {
            return false;                               /* (register indirect only [FM A.7 X:R class II]) */
        }
        bool imm;
        uint32_t iv;
        uint16_t a = move_ea(d, ea, &imm, &iv);
        if (imm) {
            return false;
        }
        if (!(w & 0x8000)) {                            /* A,X:ea X0,A */
            mv_mem(m, DSP56K_X, a, acc_read24(d, db));
            mv_reg(m, 0x0E + (unsigned)db, (uint32_t)d->x0 & W24);
        } else {                                        /* Y0,A A,Y:ea */
            mv_mem(m, DSP56K_Y, a, acc_read24(d, db));
            mv_reg(m, 0x0E + (unsigned)db, (uint32_t)d->y0 & W24);
        }
        return true;
    }
    if (top == 1) {                                     /* class I X:R / R:Y */
        unsigned ea = (w >> 8) & 0x3F;
        if (ea_reserved(ea)) {
            return false;
        }
        bool write = (w >> 15) & 1, imm;
        uint32_t iv;
        if (!(w & 0x4000)) {                            /* X:R 0001 ffdF W0MM MRRR */
            static const uint8_t ff[4] = { 0x04, 0x05, 0x0E, 0x0F };
            unsigned xr = ff[(w >> 18) & 3];
            int s2 = (w >> 17) & 1;
            unsigned d2 = (w & 0x10000) ? 0x07 : 0x06;
            uint32_t s2v = acc_read24(d, s2);
            uint16_t a = move_ea(d, ea, &imm, &iv);
            if (write) {
                mv_reg(m, xr, imm ? iv : mem_read(d, DSP56K_X, a));
            } else {
                if (imm) {
                    return false;
                }
                mv_mem(m, DSP56K_X, a, reg_read(d, xr));
            }
            mv_reg(m, d2, s2v);
        } else {                                        /* R:Y 0001 deff W1MM MRRR */
            static const uint8_t ff[4] = { 0x06, 0x07, 0x0E, 0x0F };
            int s1 = (w >> 19) & 1;
            unsigned d1 = (w & 0x40000) ? 0x05 : 0x04;
            unsigned yr = ff[(w >> 16) & 3];
            uint32_t s1v = acc_read24(d, s1);
            uint16_t a = move_ea(d, ea, &imm, &iv);
            if (write) {
                mv_reg(m, yr, imm ? iv : mem_read(d, DSP56K_Y, a));
            } else {
                if (imm) {
                    return false;
                }
                mv_mem(m, DSP56K_Y, a, reg_read(d, yr));
            }
            mv_reg(m, d1, s1v);
        }
        return true;
    }
    if (top == 2 || top == 3) {
        if ((w >> 18) & 7 || top == 3) {                /* I: 001d dddd iiii iiii */
            unsigned code = (w >> 16) & 0x1F;
            uint32_t i = (w >> 8) & 0xFF;
            if (!reg_valid(code) || code >= 0x20) {
                return false;
            }
            mv_reg(m, code, fraction_reg(code) ? i << 16 : i);
            return true;
        }
        unsigned e = (w >> 13) & 0x1F, dd = (w >> 8) & 0x1F;
        if (e == 0 && dd == 0) {
            return true;                                /* no move */
        }
        if (e == 2) {                                   /* U: 0010 0000 010M MRRR */
            static const uint8_t to_mmm[4] = { 0, 1, 2, 3 };
            if ((w >> 13) != 0x102) {
                return false;
            }
            ea_addr(d, (unsigned)to_mmm[(w >> 11) & 3] << 3 | ((w >> 8) & 7));
            return true;
        }
        if (!reg_valid(e) || !reg_valid(dd) || e >= 0x20 || dd >= 0x20) {
            return false;
        }
        mv_reg(m, dd, reg_read(d, e));                  /* R: 0010 00ee eeed dddd */
        return true;
    }
    if (top >= 4 && top <= 7) {
        unsigned ea = (w >> 8) & 0x3F;
        bool write = (w >> 15) & 1, imm = false;
        uint32_t iv = 0;
        if (top == 4 && !(w & 0x40000)) {               /* L: 0100 L0LL W1MM MRRR / W0aa aaaa */
            unsigned lll = ((w >> 17) & 4) | ((w >> 16) & 3);
            uint16_t a;
            if (w & 0x4000) {
                if (ea_reserved(ea)) {
                    return false;
                }
                a = move_ea(d, ea, &imm, &iv);
                if (imm) {
                    return false;
                }
            } else {
                a = (uint16_t)ea;
            }
            if (port_a(d, DSP56K_X, a) && port_a(d, DSP56K_Y, a)) {
                d->cyc += 2;                            /* both halves on port A: one after the other [UM A-14] */
            }
            if (write) {
                uint32_t hi = mem_read(d, DSP56K_X, a), lo = mem_read(d, DSP56K_Y, a);
                m->w[0].kind = MW_L;                    /* (a pair: hi in slot 0, lo in slot 1) */
                m->w[0].code = (uint8_t)lll;
                m->w[0].v = hi;
                m->w[1].kind = MW_L;
                m->w[1].v = lo;
                m->n = 2;
            } else {
                uint32_t hi, lo;
                l_read(d, lll, &hi, &lo);
                mv_mem(m, DSP56K_X, a, hi);
                mv_mem(m, DSP56K_Y, a, lo);
            }
            return true;
        }
        int space = (w >> 19) & 1 ? DSP56K_Y : DSP56K_X;   /* X:/Y: 01dd sddd W1MM MRRR / W0aa aaaa */
        unsigned code = ((w >> 17) & 0x18) | ((w >> 16) & 7);
        if (!reg_valid(code) || code >= 0x20 || ((w & 0x4000) && ea_reserved(ea))) {
            return false;
        }
        uint16_t a;
        /* a register stored through its own update: MOVE R0,X:(R0)+ stores the old R0, MOVE R0,X:-(R0)
           the new one (SIM56000) */
        bool pre = (w & 0x4000) && (ea >> 3) == 7;
        uint32_t src = write || pre ? 0 : reg_read(d, code);
        if (w & 0x4000) {
            a = move_ea(d, ea, &imm, &iv);
        } else {
            a = (uint16_t)ea;
        }
        if (pre && !write) {
            src = reg_read(d, code);
        }
        if (write) {
            mv_reg(m, code, imm ? iv : mem_read(d, space, a));
        } else {
            if (imm) {
                return false;
            }
            mv_mem(m, space, a, src);
        }
        return true;
    }
    /* XY: 1wmm eeff WrrM MRRR */
    static const uint8_t ee[4] = { 0x04, 0x05, 0x0E, 0x0F }, ff[4] = { 0x06, 0x07, 0x0E, 0x0F };
    unsigned xrn = (w >> 8) & 7, yrn = ((w >> 13) & 3) | (xrn < 4 ? 4 : 0);
    unsigned xreg = ee[(w >> 18) & 3], yreg = ff[(w >> 16) & 3];
    bool xw = (w >> 15) & 1, yw = (w >> 22) & 1;
    uint16_t xa = xy_addr(d, (w >> 11) & 3, xrn);
    uint16_t ya = xy_addr(d, (w >> 20) & 3, yrn);
    if (port_a(d, DSP56K_X, xa) && port_a(d, DSP56K_Y, ya)) {
        d->cyc += 2;                                    /* (as L:) */
    }
    uint32_t xv = xw ? mem_read(d, DSP56K_X, xa) : reg_read(d, xreg);
    uint32_t yv = yw ? mem_read(d, DSP56K_Y, ya) : reg_read(d, yreg);
    if (xw) {
        mv_reg(m, xreg, xv);
    } else {
        mv_mem(m, DSP56K_X, xa, xv);
    }
    if (yw) {
        mv_reg(m, yreg, yv);
    } else {
        mv_mem(m, DSP56K_Y, ya, yv);
    }
    return true;
}

static void moves_finish(dsp56k_t *d, const moves_t *m)
{
    if (m->n == 2 && m->w[0].kind == MW_L) {
        l_write(d, m->w[0].code, m->w[0].v, m->w[1].v);
        return;
    }
    moves_commit(d, m);
}

/* ======================================================================
 * Interrupts [6]
 * ====================================================================== */

static inline unsigned ipl_of(const dsp56k_t *d, int src)
{
    unsigned f;
    switch (src) {
    case SRC_IRQA: f = d->ipr & 3; break;
    case SRC_IRQB: f = (d->ipr >> 3) & 3; break;
    case SRC_HOST_RX: case SRC_HOST_TX: case SRC_HOST_CMD: f = (d->ipr >> 10) & 3; break;
    case SRC_SSI_RX: case SRC_SSI_RXE: case SRC_SSI_TX: case SRC_SSI_TXE: f = (d->ipr >> 12) & 3; break;
    case SRC_SCI_RX: case SRC_SCI_RXE: case SRC_SCI_TX: case SRC_SCI_IDLE: case SRC_SCI_TIMER:
        f = (d->ipr >> 14) & 3;
        break;
    default: return 3;
    }
    return f ? f - 1 : 4;                               /* 4: disabled */
}

/* The sources asking now: latched ones and the peripherals' levels */
static uint32_t requests(const dsp56k_t *d)
{
    uint32_t r = d->pending;
    if (d->irqa && !(d->ipr & 4)) {
        r |= 1u << SRC_IRQA;                            /* level-triggered */
    }
    if (d->irqb && !(d->ipr & 0x20)) {
        r |= 1u << SRC_IRQB;
    }
    if (d->pbc & 1) {
        if ((d->hi.hcr & HCR_HRIE) && (d->hi.hsr & HSR_HRDF)) {
            r |= 1u << SRC_HOST_RX;
        }
        if ((d->hi.hcr & HCR_HTIE) && (d->hi.hsr & HSR_HTDE)) {
            r |= 1u << SRC_HOST_TX;
        }
        if ((d->hi.hcr & HCR_HCIE) && (d->hi.hsr & HSR_HCP)) {
            r |= 1u << SRC_HOST_CMD;
        }
    }
    if ((d->ssi.crb & SSI_RIE) && (d->ssi.sr & SSISR_RDF)) {
        r |= 1u << ((d->ssi.sr & SSISR_ROE) ? SRC_SSI_RXE : SRC_SSI_RX);
    }
    if ((d->ssi.crb & SSI_TIE) && (d->ssi.sr & SSISR_TDE)) {
        r |= 1u << ((d->ssi.sr & SSISR_TUE) ? SRC_SSI_TXE : SRC_SSI_TX);
    }
    if ((d->sci.scr & SCR_RIE) && (d->sci.ssr & SSR_RDRF)) {
        r |= 1u << SRC_SCI_RX;
    }
    if ((d->sci.scr & SCR_TIE) && (d->sci.ssr & SSR_TDRE)) {
        r |= 1u << SRC_SCI_TX;
    }
    return r;
}


/* Arbitration [6.2]: the source to take now, or -1. Level 3's first, then
 * the highest level at or above SR's mask with a request, the first of its
 * sources in the order below (the sources of each level kept for the IPR:
 * this runs after every SSI word on the Indigo, and before every word of
 * the tests' reference) */
static const int8_t s_order[] = { SRC_IRQA, SRC_IRQB, SRC_HOST_CMD, SRC_HOST_RX, SRC_HOST_TX,
                                  SRC_SSI_RXE, SRC_SSI_RX, SRC_SSI_TXE, SRC_SSI_TX,
                                  SRC_SCI_RXE, SRC_SCI_RX, SRC_SCI_TX, SRC_SCI_IDLE, SRC_SCI_TIMER };
#define LEVEL3_SOURCES ((1u << SRC_ILLEGAL) | (1u << SRC_NMI) | (1u << SRC_STACK) | (1u << SRC_TRACE) | \
                        (1u << SRC_SWI))

static void levels(dsp56k_t *d)
{
    d->lvl[0] = d->lvl[1] = d->lvl[2] = 0;
    for (unsigned i = 0; i < sizeof(s_order); i++) {
        unsigned ipl = ipl_of(d, s_order[i]);
        if (ipl <= 2) {
            d->lvl[ipl] |= 1u << s_order[i];
        }
    }
    d->lvl_ipr = d->ipr;
}

/* The first of a level's sources in s_order's order, by masks (s_order is
 * rodata: on the Tab5 a walk through it was 9% of the DSP's time at IRIX's idle) */
static inline int first_in_order(uint32_t c)
{
    if (c & (1u << SRC_IRQA | 1u << SRC_IRQB)) {
        return (c & 1u << SRC_IRQA) ? SRC_IRQA : SRC_IRQB;
    }
    if (c & (1u << SRC_HOST_CMD | 1u << SRC_HOST_RX | 1u << SRC_HOST_TX)) {
        return (c & 1u << SRC_HOST_CMD) ? SRC_HOST_CMD : (c & 1u << SRC_HOST_RX) ? SRC_HOST_RX : SRC_HOST_TX;
    }
    if (c & (1u << SRC_SSI_RXE | 1u << SRC_SSI_RX)) {
        return (c & 1u << SRC_SSI_RXE) ? SRC_SSI_RXE : SRC_SSI_RX;
    }
    if (c & (1u << SRC_SSI_TXE | 1u << SRC_SSI_TX)) {
        return (c & 1u << SRC_SSI_TXE) ? SRC_SSI_TXE : SRC_SSI_TX;
    }
    return (c & 1u << SRC_SCI_RXE) ? SRC_SCI_RXE : (c & 1u << SRC_SCI_RX) ? SRC_SCI_RX :
           (c & 1u << SRC_SCI_TX) ? SRC_SCI_TX : (c & 1u << SRC_SCI_IDLE) ? SRC_SCI_IDLE : SRC_SCI_TIMER;
}

static int arbitrate(dsp56k_t *d)
{
    uint32_t r = requests(d);
    if (!r) {
        return -1;
    }
    if (r & LEVEL3_SOURCES) {                           /* (ILLEGAL, NMI, stack, trace, SWI) */
        return (r & 1u << SRC_ILLEGAL) ? SRC_ILLEGAL : (r & 1u << SRC_NMI) ? SRC_NMI :
               (r & 1u << SRC_STACK) ? SRC_STACK : (r & 1u << SRC_TRACE) ? SRC_TRACE : SRC_SWI;
    }
    if (d->lvl_ipr != d->ipr) {
        levels(d);
    }
    for (int l = 2; l >= (int)((d->sr >> 8) & 3); l--) {
        uint32_t c = r & d->lvl[l];
        if (c) {
            return first_in_order(c);
        }
    }
    return -1;
}


/* Start an interrupt's vector words: the PC frozen, its two words next */
static void take_interrupt(dsp56k_t *d, int src)
{
    uint16_t vec = src == SRC_HOST_CMD ? (uint16_t)((d->hi.cvr & 0x1F) * 2) : (uint16_t)(src * 2);
    uint32_t bit = 1u << src;                           /* (its level: arbitrate()'s masks, fresh for a
                                                           maskable source; level 3's are in none) */
    d->vec_ipl = (uint8_t)((d->lvl[2] & bit) ? 2 : (d->lvl[1] & bit) ? 1 : (d->lvl[0] & bit) ? 0 : 3);
    /* acknowledge-cleared sources [6.3 (6)] */
    d->pending &= ~(1u << src);
    if (src == SRC_HOST_CMD) {
        d->hi.hsr &= (uint8_t)~HSR_HCP;
        d->hi.cvr &= (uint8_t)~CVR_HC;
    }
    if (src == SRC_IRQA || src == SRC_IRQB) {
        /* edge mode: the latch cleared above; level mode re-asserts from the pin */
    }
    d->vec_return = d->pc;
    d->vec_addr = vec;
    d->vec_long = false;
    d->in_vector = 1;
    d->pc = vec;
    d->wait_state = 0;
}


/* A JSR run as an interrupt's vector word: the long interrupt [6.3 (5)] */
static void long_interrupt(dsp56k_t *d)
{
    d->attn = true;
    push(d, d->vec_return, d->sr);
    unsigned mask = d->vec_ipl >= 3 ? 3 : d->vec_ipl + 1u;
    d->sr = (uint16_t)((d->sr & ~(DSP56K_LF | DSP56K_T | DSP56K_S1 | DSP56K_S0 | DSP56K_I1 | DSP56K_I0)) |
                       mask << 8);
    d->scale = 0;
    d->vec_long = true;
}

void dsp56k_set_irqa(dsp56k_t *d, bool asserted)
{
    d->attn = true;
    if (asserted && !d->irqa && (d->ipr & 4)) {
        d->pending |= 1u << SRC_IRQA;                   /* the falling edge latched */
    }
    d->irqa = asserted;
    if (asserted && d->wait_state == 2) {
        d->wait_state = 0;                              /* STOP ends at IRQA */
    }
}

void dsp56k_set_irqb(dsp56k_t *d, bool asserted)
{
    d->attn = true;
    if (asserted && !d->irqb && (d->ipr & 0x20)) {
        d->pending |= 1u << SRC_IRQB;
    }
    d->irqb = asserted;
}

void dsp56k_nmi(dsp56k_t *d)
{
    d->attn = true;
    d->pending |= 1u << SRC_NMI;
}

/* ======================================================================
 * Peripherals [7]
 * ====================================================================== */

static uint16_t port_read(dsp56k_t *d, int port)
{
    uint16_t ddr = port ? d->pcddr : d->pbddr, latch = port ? d->pcd : d->pbd;
    uint16_t in = d->bus.port_in ? d->bus.port_in(d->bus.ctx, port) : 0;
    return (uint16_t)((latch & ddr) | (in & ~ddr));
}

static void port_changed(dsp56k_t *d, int port)
{
    if (d->bus.port_out) {
        if (port) {
            d->bus.port_out(d->bus.ctx, 1, (uint16_t)(d->pcd & d->pcddr & ~d->pcc & 0x1FF),
                            (uint16_t)(d->pcddr & ~d->pcc & 0x1FF));
        } else if (!(d->pbc & 1)) {
            d->bus.port_out(d->bus.ctx, 0, (uint16_t)(d->pbd & d->pbddr & 0x7FFF), (uint16_t)(d->pbddr & 0x7FFF));
        }
    }
}

/* The host interface's state after a change on either side [7.1] */
static void host_update(dsp56k_t *d)
{
    /* the host's TX to the DSP's HRX when HRX is free */
    if (!(d->hi.isr & ISR_TXDE) && !(d->hi.hsr & HSR_HRDF)) {
        d->hi.hrx = (uint32_t)d->hi.tx[0] << 16 | (uint32_t)d->hi.tx[1] << 8 | d->hi.tx[2];
        d->hi.hsr |= HSR_HRDF;
        d->hi.isr |= ISR_TXDE;
    }
    /* the DSP's HTX to the host's RX when RX is free */
    if (!(d->hi.hsr & HSR_HTDE) && !(d->hi.isr & ISR_RXDF)) {
        d->hi.rx[0] = (uint8_t)(d->hi.htx >> 16);
        d->hi.rx[1] = (uint8_t)(d->hi.htx >> 8);
        d->hi.rx[2] = (uint8_t)d->hi.htx;
        d->hi.isr |= ISR_RXDF;
        d->hi.hsr |= HSR_HTDE;
    }
    if ((d->hi.isr & ISR_TXDE) && !(d->hi.hsr & HSR_HRDF)) {
        d->hi.isr |= ISR_TRDY;
    } else {
        d->hi.isr &= (uint8_t)~ISR_TRDY;
    }
    d->hi.isr = (uint8_t)((d->hi.isr & ~(ISR_HF2 | ISR_HF3)) | ((d->hi.hcr & 0x18)));
    d->hi.hsr = (uint8_t)((d->hi.hsr & ~0x18) | (d->hi.icr & (ICR_HF0 | ICR_HF1)));
    bool hreq = (d->pbc & 1) && (((d->hi.icr & ICR_RREQ) && (d->hi.isr & ISR_RXDF)) ||
                                 ((d->hi.icr & ICR_TREQ) && (d->hi.isr & ISR_TXDE)));
    if (hreq) {
        d->hi.isr |= ISR_HREQ;
    } else {
        d->hi.isr &= (uint8_t)~ISR_HREQ;
    }
    if (hreq != d->hi.hreq) {
        d->hi.hreq = hreq;
        if (d->bus.hreq) {
            d->bus.hreq(d->bus.ctx, hreq);
        }
    }
}

static void host_reset(dsp56k_t *d)
{
    d->hi.hcr = 0;
    d->hi.hsr = HSR_HTDE;
    d->hi.icr = 0;
    d->hi.cvr = 0x12;
    d->hi.isr = ISR_TXDE | ISR_TRDY;
    d->hi.ivr = 0x0F;
    d->hi.hrx = d->hi.htx = 0;
    memset(d->hi.rx, 0, sizeof(d->hi.rx));
    memset(d->hi.tx, 0, sizeof(d->hi.tx));
    host_update(d);
}

uint8_t dsp56k_host_read(dsp56k_t *d, int reg)
{
    d->attn = true;
    switch (reg & 7) {
    case DSP56K_HOST_ICR: return d->hi.icr;
    case DSP56K_HOST_CVR: return d->hi.cvr;
    case DSP56K_HOST_ISR: return d->hi.isr;
    case DSP56K_HOST_IVR: return d->hi.ivr;
    case DSP56K_HOST_UNUSED: return 0;
    case DSP56K_HOST_RXH: return d->hi.rx[0];
    case DSP56K_HOST_RXM: return d->hi.rx[1];
    default: {
        uint8_t v = d->hi.rx[2];
        if (d->hi.isr & ISR_RXDF) {
            d->hi.isr &= (uint8_t)~ISR_RXDF;
            host_update(d);
        }
        return v;
    }
    }
}

void dsp56k_host_write(dsp56k_t *d, int reg, uint8_t v)
{
    d->attn = true;
    switch (reg & 7) {
    case DSP56K_HOST_ICR:
        d->hi.icr = v & 0x7B;
        if (v & ICR_INIT) {                             /* [UM T10-4]: the modes' initialisation */
            if (v & ICR_TREQ) {
                d->hi.isr |= ISR_TXDE;
                d->hi.hsr &= (uint8_t)~HSR_HRDF;
            }
            if (v & ICR_RREQ) {
                d->hi.isr &= (uint8_t)~ISR_RXDF;
                d->hi.hsr |= HSR_HTDE;
            }
        }
        break;
    case DSP56K_HOST_CVR:
        d->hi.cvr = v & 0x9F;
        if (v & CVR_HC) {
            d->hi.hsr |= HSR_HCP;
        } else {
            d->hi.hsr &= (uint8_t)~HSR_HCP;
        }
        break;
    case DSP56K_HOST_IVR:
        d->hi.ivr = v;
        break;
    case DSP56K_HOST_RXH:
        d->hi.tx[0] = v;
        break;
    case DSP56K_HOST_RXM:
        d->hi.tx[1] = v;
        break;
    case DSP56K_HOST_RXL:
        d->hi.tx[2] = v;
        d->hi.isr &= (uint8_t)~ISR_TXDE;
        break;
    default:
        break;
    }
    host_update(d);
}

static void ssi_reset(dsp56k_t *d)
{
    d->ssi.tx_live = false;
    d->ssi.cra = d->ssi.crb = 0;
    d->ssi.sr = SSISR_TDE;
    d->ssi.tsr = false;
}

uint32_t dsp56k_ssi_slot(dsp56k_t *d, uint32_t rx, unsigned rx_flags, unsigned *tx_flags)
{
    if (d->ssi.crb & (SSI_TIE | SSI_RIE)) {
        d->attn = true;                                 /* (TDE and RDF: requests only with these) */
    }
    unsigned f = 0;
    uint32_t tx = 0;
    if ((d->pcc & 0x1F8) == 0) {                        /* the SSI held in reset */
        *tx_flags = 0;
        return 0;
    }
    if (rx_flags & DSP56K_SSI_RX_ONLY) {
        /* the receiver's clock alone: RFS, the word in (TX, TFS untouched) */
        d->ssi.sr = (uint8_t)((d->ssi.sr & ~0x08) | ((rx_flags & DSP56K_SSI_FIRST) ? 0x08 : 0));
        if ((d->ssi.crb & SSI_RE) && (rx_flags & DSP56K_SSI_RX_VALID)) {
            if (d->ssi.sr & SSISR_RDF) {
                d->ssi.sr |= SSISR_ROE;
            } else {
                d->ssi.rx = rx & W24;
                d->ssi.sr |= SSISR_RDF;
            }
        }
        *tx_flags = 0;
        return 0;
    }
    if (rx_flags & DSP56K_SSI_FIRST) {
        d->ssi.sr |= 0x0C;                              /* TFS, RFS */
    } else {
        d->ssi.sr &= (uint8_t)~0x0C;
    }
    /* "When TE is set and a frame sync is detected, the transmit portion of
     * the SSI is enabled for that frame" [UM 11.3.3.2]: TE set within a
     * frame waits for the next one's first slot. A Falcon demo (Ribbit)
     * sets TE with TIE a few instructions before its handler writes TX and
     * has no handler for the underrun's exception vector: enabled at once,
     * the next of its 8 slots a frame underran and that vector ran forever
     */
    if (!(d->ssi.crb & SSI_TE)) {
        d->ssi.tx_live = false;
    } else if (rx_flags & DSP56K_SSI_FIRST) {
        d->ssi.tx_live = true;
    }
    if (d->ssi.tx_live) {
        if (d->ssi.tsr) {
            d->ssi.tsr = false;
        } else if (d->ssi.sr & SSISR_TDE) {
            d->ssi.sr |= SSISR_TUE;                     /* underrun: the last word again */
            tx = d->ssi.last_tx;
            f = DSP56K_SSI_TX_VALID | DSP56K_SSI_TX_UNDERRUN;
        } else {
            tx = d->ssi.tx;
            d->ssi.last_tx = tx;
            d->ssi.sr |= SSISR_TDE;
            f = DSP56K_SSI_TX_VALID;
        }
    }
    if ((d->ssi.crb & SSI_RE) && (rx_flags & DSP56K_SSI_RX_VALID)) {
        if (d->ssi.sr & SSISR_RDF) {
            d->ssi.sr |= SSISR_ROE;                     /* overrun: the new word lost */
        } else {
            d->ssi.rx = rx & W24;
            d->ssi.sr |= SSISR_RDF;
        }
    }
    *tx_flags = f;
    return tx;
}


static void sci_reset(dsp56k_t *d)
{
    d->sci.scr = d->sci.sccr = 0;
    d->sci.ssr = SSR_TRNE | SSR_TDRE;
    d->next_timer = UINT64_MAX;
}

/* The SCI timer's period in clocks: the async rate [7.3] */
static uint64_t sci_timer_period(const dsp56k_t *d)
{
    uint32_t cd = (d->sci.sccr & 0xFFF) + 1u, scp = (d->sci.sccr & 0x2000) ? 8u : 1u;
    return 64ull * scp * cd;
}

static void sci_timer_update(dsp56k_t *d)
{
    bool on = (d->sci.scr & SCR_TMIE) && (d->pcc & 7);
    if (!on) {
        d->next_timer = UINT64_MAX;
    } else if (d->next_timer == UINT64_MAX) {
        d->next_timer = d->clk + sci_timer_period(d);
    }
}

void dsp56k_sci_receive(dsp56k_t *d, uint16_t data)
{
    d->attn = true;
    if (!(d->sci.scr & SCR_RE)) {
        return;
    }
    if (d->sci.ssr & SSR_RDRF) {
        d->sci.ssr |= 0x10;                             /* OR */
        return;
    }
    d->sci.srx = data;
    d->sci.ssr |= SSR_RDRF;
}

/* The peripherals and the IPR: a hardware reset and the RESET instruction
 * (which leaves the BCR alone [UM Table 8-11]) */
static void periph_reset(dsp56k_t *d)
{
    d->attn = true;
    d->ipr = 0;
    d->pbc = 0;
    d->pbddr = 0;
    d->pcc = 0;
    d->pcddr = 0;
    host_reset(d);
    ssi_reset(d);
    sci_reset(d);
}

static uint32_t periph_read(dsp56k_t *d, uint16_t a)
{
    /* Attention only where a machine's callback runs (the host interface's
       HREQ, the ports): a read otherwise changes nothing or takes a request
       away (RX's, the SCI's), which makes no interrupt due (2026-12-08: the
       PROM's chime polls SSISR every sample, and each took the full step) */
    if (a == 0xFFEB || a == 0xFFE4 || a == 0xFFE5) {
        d->attn = true;
    }
    switch (a) {
    case 0xFFFF: return d->ipr;
    case 0xFFFE: return d->bcr;
    case 0xFFE0: return d->pbc;
    case 0xFFE1: return d->pcc;
    case 0xFFE2: return d->pbddr;
    case 0xFFE3: return d->pcddr;
    case 0xFFE4: return port_read(d, 0);
    case 0xFFE5: return port_read(d, 1);
    case 0xFFE8: return d->hi.hcr;
    case 0xFFE9: return d->hi.hsr;
    case 0xFFEB: {
        uint32_t v = d->hi.hrx;
        if (d->hi.hsr & HSR_HRDF) {
            d->hi.hsr &= (uint8_t)~HSR_HRDF;
            host_update(d);
        }
        return v;
    }
    case 0xFFEC: return d->ssi.cra;
    case 0xFFED: return d->ssi.crb;
    case 0xFFEE: return d->ssi.sr;
    case 0xFFEF: {
        uint32_t v = d->ssi.rx;
        d->ssi.sr &= (uint8_t)~(SSISR_RDF | SSISR_ROE);
        return v;
    }
    case 0xFFF0: return d->sci.scr;
    case 0xFFF1: return d->sci.ssr;
    case 0xFFF2: return d->sci.sccr;
    case 0xFFF4: case 0xFFF5: case 0xFFF6: {
        uint32_t v = (uint32_t)(d->sci.srx & 0xFF) << (8 * (a - 0xFFF4));
        d->sci.ssr &= (uint8_t)~(SSR_RDRF | 0x10);
        return v;
    }
    default: return 0;
    }
}


static void periph_write(dsp56k_t *d, uint16_t a, uint32_t v)
{
    if (a != 0xFFEF) {
        d->attn = true;                                 /* (TX only takes TDE's request away: none due) */
    }
    switch (a) {
    case 0xFFFF:
        d->ipr = (uint16_t)(v & 0xFC3F);
        break;
    case 0xFFFE:
        d->bcr = (uint16_t)v;
        d->ws[0] = (uint8_t)((v >> 12) & 15);
        d->ws[1] = (uint8_t)((v >> 8) & 15);
        d->ws[2] = (uint8_t)((v >> 4) & 15);
        d->ws[3] = (uint8_t)(v & 15);
        build_waits(d);
        break;
    case 0xFFE0:
        if ((d->pbc & 1) && !(v & 1)) {
            host_reset(d);                              /* the host interface back in reset */
        }
        d->pbc = (uint16_t)(v & 1);
        host_update(d);
        port_changed(d, 0);
        break;
    case 0xFFE1:
        if ((v & 0x1F8) == 0 && (d->pcc & 0x1F8)) {
            ssi_reset(d);
        }
        if ((v & 7) == 0 && (d->pcc & 7)) {
            sci_reset(d);
        }
        d->pcc = (uint16_t)(v & 0x1FF);
        sci_timer_update(d);
        port_changed(d, 1);
        break;
    case 0xFFE2: d->pbddr = (uint16_t)(v & 0x7FFF); port_changed(d, 0); break;
    case 0xFFE3: d->pcddr = (uint16_t)(v & 0x1FF); port_changed(d, 1); break;
    case 0xFFE4: d->pbd = (uint16_t)(v & 0x7FFF); port_changed(d, 0); break;
    case 0xFFE5: d->pcd = (uint16_t)(v & 0x1FF); port_changed(d, 1); break;
    case 0xFFE8:
        d->hi.hcr = (uint8_t)(v & 0x1F);
        host_update(d);
        break;
    case 0xFFEB:
        d->hi.htx = v & W24;
        d->hi.hsr &= (uint8_t)~HSR_HTDE;
        host_update(d);
        break;
    case 0xFFEC: d->ssi.cra = (uint16_t)v; break;
    case 0xFFED:
        d->ssi.crb = (uint16_t)v;
        if (d->bus.ssi_flags) {
            d->bus.ssi_flags(d->bus.ctx, v & 3);
        }
        break;
    case 0xFFEE:                                        /* TSR: the next slot high-Z */
        d->ssi.tsr = true;
        d->ssi.sr &= (uint8_t)~(SSISR_TDE | SSISR_TUE);
        break;
    case 0xFFEF:
        d->ssi.tx = v & W24;
        d->ssi.sr &= (uint8_t)~(SSISR_TDE | SSISR_TUE);
        break;
    case 0xFFF0:
        d->sci.scr = (uint16_t)v;
        sci_timer_update(d);
        break;
    case 0xFFF2:
        d->sci.sccr = (uint16_t)v;
        if (d->next_timer != UINT64_MAX) {
            d->next_timer = d->clk + sci_timer_period(d);
        }
        break;
    case 0xFFF3: d->sci.stxa = (uint8_t)v; break;
    case 0xFFF4: case 0xFFF5: case 0xFFF6:
        d->sci.stx = (uint16_t)((v >> (8 * (a - 0xFFF4))) & 0xFF);
        if ((d->sci.scr & SCR_TE) && d->bus.sci_tx) {
            d->bus.sci_tx(d->bus.ctx, d->sci.stx);
        }
        d->sci.ssr |= SSR_TDRE | SSR_TRNE;              /* (sent at once) */
        break;
    default:
        break;
    }
}


/* ======================================================================
 * Reset
 * ====================================================================== */

/* A decode table afresh: every entry W24 (word $FFFFFF by execute(): a fresh
 * entry's word that matches runs right, only slower) */
static void ops_clear(uint32_t *ops, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        ops[i] = W24;
    }
}

void dsp56k_set_ops(dsp56k_t *d, uint32_t *ops)
{
    if (ops) {
        ops_clear(ops, DSP56K_OPS_FULL);
        d->ops = ops;
        d->ops_mask = DSP56K_OPS_FULL - 1;
    } else {
        ops_clear(d->ops_own, DSP56K_OPS);
        d->ops = d->ops_own;
        d->ops_mask = DSP56K_OPS - 1;
    }
}

void dsp56k_set_bcr(dsp56k_t *d, uint16_t bcr)
{
    d->bcr = bcr;
    d->ws[0] = (uint8_t)((bcr >> 12) & 15);
    d->ws[1] = (uint8_t)((bcr >> 8) & 15);
    d->ws[2] = (uint8_t)((bcr >> 4) & 15);
    d->ws[3] = (uint8_t)(bcr & 15);
    build_waits(d);
}

void dsp56k_init(dsp56k_t *d, const dsp56k_bus_t *bus)
{
    memset(d, 0, sizeof(*d));
    ops_clear(d->ops_own, DSP56K_OPS);
    d->ops = d->ops_own;
    d->ops_mask = DSP56K_OPS - 1;
    if (bus) {
        d->bus = *bus;
    }
    for (int i = 0; i < 256; i++) {
        d->boot_page[i] = dsp56k_bootrom[i & 31];
    }
    d->next_timer = UINT64_MAX;
    d->frame_next = UINT64_MAX;
    d->frame_step = 1ull << 32;
    dsp56k_set_reset(d, true, 0);
}

void dsp56k_set_reset(dsp56k_t *d, bool asserted, int mode_pins)
{
    d->attn = true;
    if (asserted) {
        d->in_reset = true;
        for (int i = 0; i < 8; i++) {
            d->m[i] = 0xFFFF;
        }
        d->sp = 0;
        set_sr(d, 0x0300);
        d->omr &= (uint8_t)~(DSP56K_DE | DSP56K_SD | DSP56K_EA);
        d->la = 0xFFFF;                                 /* (unspecified; ours) */
        d->rep_count = 0;
        d->in_vector = 0;
        d->wait_state = 0;
        d->pending = 0;
        d->idle_clk = 0;
        d->omr_data_delay = d->omr_fetch_delay = 0;
        d->bcr = 0xFFFF;                                /* (port A: 15 wait states everywhere) */
        for (int i = 0; i < 4; i++) {
            d->ws[i] = 15;
        }
        build_waits(d);
        periph_reset(d);
        build_pages(d, true, true);
        return;
    }
    if (!d->in_reset) {
        return;
    }
    d->in_reset = false;
    d->mode_pins = (uint8_t)(mode_pins & 3);
    d->omr = (uint8_t)((d->omr & ~3) | d->mode_pins);
    d->pc = d->mode_pins == 2 ? 0xE000 : 0x0000;
    build_pages(d, true, true);
}

/* ======================================================================
 * Instructions [4.4]
 * ====================================================================== */

static void illegal(dsp56k_t *d)
{
    d->pending |= 1u << SRC_ILLEGAL;
    d->illegal_seen++;
    d->attn = true;
}

static void jump(dsp56k_t *d, uint16_t target)
{
    d->pc = target;
    if (d->ws[2] && !((d->omr & 3) != 3 && target < 0x200)) {
        d->cyc += 2u * d->ws[2];                        /* the pipeline's refill [FM TA-11] */
    }
}

/* A JSR (JScc, JSCLR, JSSET; d->pc already past it) whose last word is at
 * LA, a DO loop's last instruction: a two-word one at LA-1 is allowed (the
 * manual forbids only those that begin at LA, and two-word JMP, Jcc, JCLR
 * and JSET at LA-1 [FM DO, Restrictions]). The loop's end comes at LA's
 * fetch, before the JSR runs, so the return address stacked is the loop's
 * start (LC one less) or, on its last pass, the instruction after the
 * loop (the loop pulled first). Gloop's last part on the Falcon has one
 * (its 3D object) and Eko System too: without this the routine came back
 * past the loop, its two entries still stacked, and the DSP sent only
 * empty lists or waited for words never sent (2026-12-17, against
 * Hatari's core) */
static void jsr(dsp56k_t *d, uint16_t target)
{
    if (d->in_vector) {
        long_interrupt(d);
    } else {
        if ((d->sr & DSP56K_LF) && (uint16_t)(d->pc - 1) == d->la) {
            loop_end(d);
        }
        push(d, d->pc, d->sr);
    }
    jump(d, target);
}

/* A bit instruction's or J*bit's operand: aa / ea / pp / register; *space
 * -1 for a register (code in *addr) */
static bool bit_operand(dsp56k_t *d, uint32_t w, int *space, uint16_t *addr)
{
    unsigned form = (w >> 14) & 3, f6 = (w >> 8) & 0x3F;
    int s = (w >> 6) & 1 ? DSP56K_Y : DSP56K_X;
    switch (form) {
    case 0: *space = s; *addr = (uint16_t)f6; return true;
    case 1: {
        bool imm;
        uint32_t iv;
        if (ea_reserved(f6)) {
            return false;
        }
        *space = s;
        *addr = move_ea(d, f6, &imm, &iv);
        return !imm;
    }
    case 2: *space = s; *addr = (uint16_t)(0xFFC0 + f6); return true;
    default: *space = -1; *addr = (uint16_t)f6; return reg_valid(f6);
    }
}

static uint32_t operand_read(dsp56k_t *d, int space, uint16_t addr)
{
    return space < 0 ? reg_read(d, addr) : mem_read(d, space, addr);
}

static void operand_write(dsp56k_t *d, int space, uint16_t addr, uint32_t v)
{
    if (space < 0) {
        reg_write(d, addr, v);
    } else {
        mem_write(d, space, addr, v);
    }
}

/* DO and REP's count source: #xxx / register / X:Y:ea / aa */
static bool loop_count(dsp56k_t *d, uint32_t w, uint32_t *count)
{
    if (w & 0x80) {
        *count = ((w >> 8) & 0xFF) | ((w & 0xF) << 8);
        return true;
    }
    unsigned form = (w >> 14) & 3, f6 = (w >> 8) & 0x3F;
    int s = (w >> 6) & 1 ? DSP56K_Y : DSP56K_X;
    switch (form) {
    case 0: *count = mem_read(d, s, (uint16_t)f6) & 0xFFFF; return true;
    case 1: {
        bool imm;
        uint32_t iv;
        if (ea_reserved(f6)) {
            return false;
        }
        uint16_t a = move_ea(d, f6, &imm, &iv);
        if (imm) {
            return false;
        }
        *count = mem_read(d, s, a) & 0xFFFF;
        return true;
    }
    case 3:
        if (!reg_valid(f6)) {
            return false;
        }
        *count = reg_read(d, f6) & 0xFFFF;              /* (A/B limited; SSH pops) */
        return true;
    default:
        return false;
    }
}

/* NOP, RTI, ILLEGAL, SWI, RTS, RESET, WAIT, STOP, ENDDO, ANDI, ORI (execute()'s and the short way's) */
static void exec_c0(dsp56k_t *d, uint32_t w)
{
    unsigned b19_16 = (w >> 16) & 0xF;
    (void)b19_16;
    switch (w) {
    case 0x000000: return;                          /* NOP */
    case 0x000004:                                  /* RTI */
        d->pc = d->ssh[d->sp & 15];
        set_sr(d, d->ssl[d->sp & 15]);
        pull(d);
        jump(d, d->pc);
        d->cyc += 2;
        return;
    case 0x000005: illegal(d); d->illegal_seen--; d->cyc += 6; return;   /* ILLEGAL */
    case 0x000006: d->pending |= 1u << SRC_SWI; d->attn = true; d->cyc += 6; return;   /* SWI */
    case 0x00000C:                                  /* RTS */
        d->pc = d->ssh[d->sp & 15];
        pull(d);
        jump(d, d->pc);
        d->cyc += 2;
        return;
    case 0x000084:                                  /* RESET: the peripherals */
        periph_reset(d);
        d->cyc += 2;
        return;
    case 0x000086: d->wait_state = 1; d->attn = true; return;      /* WAIT */
    case 0x000087: d->wait_state = 2; d->attn = true; return;      /* STOP */
    case 0x00008C:                                  /* ENDDO */
        d->sr = (uint16_t)((d->sr & ~DSP56K_LF) | (d->ssl[d->sp & 15] & DSP56K_LF));
        pull(d);
        d->la = d->ssh[d->sp & 15];
        d->lc = d->ssl[d->sp & 15];
        pull(d);
        return;
    default:
        break;
    }
    if ((w & 0xFF00FC) == 0x0000B8 || (w & 0xFF00FC) == 0x0000F8) {   /* ANDI / ORI */
        uint8_t i = (uint8_t)(w >> 8);
        bool or = (w & 0x40) != 0;
        switch (w & 3) {
        case 0: set_sr(d, (uint16_t)(or ? d->sr | (unsigned)i << 8 : d->sr & ((unsigned)i << 8 | 0xFF))); return;
        case 1: set_sr(d, (uint16_t)(or ? d->sr | i : d->sr & (0xFF00u | i))); return;
        case 2: set_omr(d, (uint8_t)(or ? d->omr | i : d->omr & i)); return;
        default: break;
        }
    }
    illegal(d);
    return;
}

/* MOVEC (execute()'s and the short way's) */
static void exec_movec(dsp56k_t *d, uint32_t w)
{
    unsigned b19_16 = (w >> 16) & 0xF;
    (void)b19_16;
    unsigned c = 0x20 | (w & 0x1F);
    if (!reg_valid(c) || (w & 0x20) == 0) {
        illegal(d);
        return;
    }
    if (w & 0x80) {                                 /* MOVEC #xx,D1: 101d dddd */
        if (w & 0x40) {
            illegal(d);                             /* (111d dddd: reserved) */
            return;
        }
        reg_write(d, c, (w >> 8) & 0xFF);
        return;
    }
    int s = (w >> 6) & 1 ? DSP56K_Y : DSP56K_X;
    bool write = (w >> 15) & 1, imm = false;
    uint32_t iv = 0;
    uint16_t a;
    if ((w & 0x4000) && ea_reserved((w >> 8) & 0x3F)) {
        illegal(d);
        return;
    }
    if (w & 0x4000) {
        a = move_ea(d, (w >> 8) & 0x3F, &imm, &iv);
    } else {
        a = (uint16_t)((w >> 8) & 0x3F);
    }
    if (write) {
        reg_write(d, c, imm ? iv : mem_read(d, s, a));
    } else if (!imm) {
        mem_write(d, s, a, reg_read(d, c));
    } else {
        illegal(d);
    }
    return;
}

/* Bit operations, J*bit, Jcc/JMP/JScc/JSR ea (execute()'s and the short way's) */
static void exec_bits(dsp56k_t *d, uint32_t w)
{
    unsigned b19_16 = (w >> 16) & 0xF;
    (void)b19_16;
    bool sub = b19_16 == 0xB;
    unsigned form = (w >> 14) & 3;
    if (form == 3 && (w & 0x80)) {                  /* Jcc/JMP/JScc/JSR ea */
        bool imm;
        uint32_t iv;
        if (ea_reserved((w >> 8) & 0x3F)) {
            illegal(d);
            return;
        }
        uint16_t target = move_ea(d, (w >> 8) & 0x3F, &imm, &iv);
        if (imm || ((w & 0xF0) != 0x80 && (w & 0xF0) != 0xA0) || ((w & 0xF0) == 0x80 && (w & 0xF))) {
            illegal(d);
            return;
        }
        d->cyc += 2;
        if ((w & 0xF0) == 0x80 || cond(d, w & 0xF)) {
            if (sub) {
                jsr(d, target);
            } else {
                d->spin = (w & 0xF0) == 0x80 && target == (uint16_t)(d->pc - dsp56k_insn_words(w));
                jump(d, target);
            }
        }
        return;
    }
    int space;
    uint16_t addr;
    unsigned bit = w & 0x1F;
    bool jbit = form == 3 ? (w & 0x40) == 0 : (w & 0x80) != 0;
    if (bit > 23 || (jbit && form == 1 && ((w >> 11) & 7) == 6)) {
        illegal(d);
        return;
    }
    if (!bit_operand(d, w, &space, &addr)) {
        illegal(d);
        return;
    }
    uint32_t v = operand_read(d, space, addr);
    bool was = (v >> bit) & 1;
    if (jbit) {                                     /* JCLR/JSET/JSCLR/JSSET #n,op,xxxx: the CCR
                                                       unchanged but L [FM Table A-5] */
        uint16_t target = (uint16_t)ext_word(d);
        bool want = (w >> 5) & 1;
        d->cyc += 2;
        if (was == want) {
            if (sub) {
                jsr(d, target);
            } else {
                /* polling an on-chip peripheral's bit in place: it changes only at an event */
                d->spin = target == (uint16_t)(d->pc - 2) && space == DSP56K_X && addr >= 0xFFC0;
                jump(d, target);
            }
        }
        return;
    }
    /* BCLR (A, bit 5 0) BSET (A, 1) BCHG (B, 0) BTST (B, 1): C the bit before */
    flag_c(d, was);
    bool set = (w >> 5) & 1;
    d->cyc += 2;
    if (sub && set) {
        return;                                     /* BTST */
    }
    uint32_t nv = sub ? v ^ (1u << bit) : set ? v | (1u << bit) : v & ~(1u << bit);
    operand_write(d, space, addr, nv);
    return;
}

/* JMP / JSR xxx (execute()'s and the short way's) */
static void exec_jxxx(dsp56k_t *d, uint32_t w)
{
    unsigned b19_16 = (w >> 16) & 0xF;
    (void)b19_16;
    if (w & 0xF000) {
        illegal(d);
        return;
    }
    d->cyc += 2;
    if (b19_16 == 0xD) {
        jsr(d, (uint16_t)(w & 0xFFF));
    } else {
        d->spin = (w & 0xFFF) == (uint16_t)(d->pc - 1);    /* JMP *: a program's end */
        jump(d, (uint16_t)(w & 0xFFF));
    }
    return;
}

/* Jcc / JScc xxx (execute()'s and the short way's) */
static void exec_jcc(dsp56k_t *d, uint32_t w)
{
    unsigned b19_16 = (w >> 16) & 0xF;
    (void)b19_16;
    d->cyc += 2;
    if (cond(d, (w >> 12) & 0xF)) {
        if (b19_16 == 0xF) {
            jsr(d, (uint16_t)(w & 0xFFF));
        } else {
            jump(d, (uint16_t)(w & 0xFFF));
        }
    }
}

/* One instruction word w at d->pc - 1 (the PC already past it) */
static void execute(dsp56k_t *d, uint32_t w)
{
    unsigned top = w >> 20;
    d->cyc += 2;
    if (top != 0 || ((w >> 17) == 4 && !(w & 0x4000))) {
        moves_t m;
        uint8_t op = (uint8_t)w;
        if (!parallel_move(d, w, &m)) {
            illegal(d);
            return;
        }
        if (!alu(d, op)) {
            illegal(d);
            return;
        }
        moves_finish(d, &m);
        return;
    }
    unsigned b19_16 = (w >> 16) & 0xF;
    switch (b19_16) {
    case 0x0:
        exec_c0(d, w);
        return;
    case 0x1:
        if ((w & 0xFFFFC7) == 0x018040) {               /* DIV S,D */
            int db = (w >> 3) & 1;
            static const uint8_t jj[4] = { 0, 2, 1, 3 };   /* X0 Y0 X1 Y1 */
            unsigned j = jj[(w >> 4) & 3];
            int32_t s = j == 0 ? d->x0 : j == 1 ? d->x1 : j == 2 ? d->y0 : d->y1;
            int64_t dv = acc(d, db);
            bool x = (dv < 0) != (s < 0);
            bool v = (dv ^ (dv << 1)) < 0;
            int64_t r = (int64_t)(((uint64_t)dv << 1) | ((d->sr & DSP56K_C) ? 0x100u : 0));
            r = x ? (int64_t)((uint64_t)r + ((uint64_t)(int64_t)s << 32)) :
                    (int64_t)((uint64_t)r - ((uint64_t)(int64_t)s << 32));
            acc_set(d, db, r);
            flag_v(d, v);
            flag_c(d, r >= 0);
            return;
        }
        if ((w & 0xFFF8F7) == 0x01D815) {               /* NORM Rn,D */
            int db = (w >> 3) & 1;
            unsigned rn = (w >> 8) & 7;
            int64_t dv = acc(d, db), r;
            uint16_t sr = d->sr;
            bool e = sr & DSP56K_E, u = sr & DSP56K_U, z = sr & DSP56K_Z;
            if (!e && u && !z) {
                bool v = (dv ^ (dv << 1)) < 0;
                r = (int64_t)((uint64_t)dv << 1);
                d->r[rn]--;
                acc_set(d, db, r);
                flags_eunz(d, r);
                flag_v(d, v);
            } else if (e) {
                r = (dv >> 1) & ~(int64_t)0xFF;
                d->r[rn]++;
                acc_set(d, db, r);
                flags_eunz(d, r);
                flag_v(d, false);
            } else {                                    /* no shift: the flags still from D, V cleared */
                flags_eunz(d, dv);                      /* (SIM56000: 600 random D and CCRs) */
                flag_v(d, false);
            }
            return;
        }
        illegal(d);
        return;
    case 0x2: case 0x3: {                               /* Tcc */
        if ((w & 0x0880) || (b19_16 == 2 && (w & 0x0707))) {
            illegal(d);
            return;
        }
        unsigned jd = (w >> 3) & 0xF;
        int db = jd & 1;
        int64_t s;
        switch (jd >> 1) {
        case 0: s = acc(d, !db); break;                 /* B,A / A,B */
        case 4: s = align24(d->x0); break;
        case 5: s = align24(d->y0); break;
        case 6: s = align24(d->x1); break;
        case 7: s = align24(d->y1); break;
        default: illegal(d); return;
        }
        if (cond(d, (w >> 12) & 0xF)) {
            acc_set(d, db, s);
            if (b19_16 == 3) {
                d->r[w & 7] = d->r[(w >> 8) & 7];
            }
        }
        return;
    }
    case 0x4:
        if ((w & 0xFFE0F0) == 0x044010) {               /* LUA */
            unsigned rn = (w >> 8) & 7, mm = (w >> 11) & 3;
            uint16_t v = agu_update(d, (int)rn, mm < 2 ? d->n[rn] : 1, !(mm & 1));
            if (w & 8) {
                d->n[w & 7] = v;
            } else {
                d->r[w & 7] = v;
            }
            d->cyc += 2;
            return;
        }
        if ((w & 0xFF40E0) == 0x0440A0) {               /* MOVEC S1,D2 / S2,D1 (registers) */
            unsigned e = (w >> 8) & 0x3F, c = 0x20 | (w & 0x1F);
            if (!reg_valid(e) || !reg_valid(c)) {
                illegal(d);
                return;
            }
            if (w & 0x8000) {
                reg_write(d, c, reg_read(d, e));
            } else {
                reg_write(d, e, reg_read(d, c));
            }
            return;
        }
        illegal(d);
        return;
    case 0x5:
        exec_movec(d, w);
        return;
    case 0x6: {                                         /* DO / REP */
        uint32_t count;
        bool rep = (w & 0x20) != 0;
        bool ok = (w & 0x80) ? ((w & 0xF0) == 0x80 || (w & 0xF0) == 0xA0)
                             : (((w >> 14) & 3) == 3 ? (w & 0xDF) == 0 : (w & 0x9F) == 0);
        if (!ok || (!(w & 0x80) && ((w >> 14) & 3) == 2) ||    /* (#xxx's count fills bits 15-8: any) */
            (!rep && !(w & 0x80) && ((w >> 14) & 3) == 1 && ((w >> 11) & 7) == 6)) {
            illegal(d);                                 /* (DO's ea: no absolute: its LA is the second word) */
            return;
        }
        if (!loop_count(d, w, &count)) {
            illegal(d);
            return;
        }
        if (rep) {
            d->rep_lc = d->lc;
            d->rep_count = count ? count : 65536;
            d->attn = true;
            d->lc = (uint16_t)count;
            d->cyc += 2;
            return;
        }
        uint16_t la = (uint16_t)ext_word(d);
        push(d, d->la, d->lc);
        d->lc = (uint16_t)count;
        push(d, d->pc, d->sr);
        d->la = la;
        d->sr |= DSP56K_LF;
        d->cyc += 2;
        return;
    }
    case 0x7: {                                         /* MOVEM */
        unsigned code = w & 0x3F;
        bool write = (w >> 15) & 1, imm = false;
        uint32_t iv = 0;
        uint16_t a;
        if (!reg_valid(code) || ((w & 0x4000) ? (w & 0xC0) != 0x80 : (w & 0xC0) != 0) ||
            ((w & 0x4000) && (((w >> 8) & 0x3F) == 0x34 || ea_reserved((w >> 8) & 0x3F)))) {
            illegal(d);                                 /* (no immediate: P: memory only) */
            return;
        }
        bool pre = (w & 0x4000) && ((w >> 11) & 7) == 7;
        uint32_t src = write || pre ? 0 : reg_read(d, code);   /* (the old Rn but for -(Rn): as above) */
        if (w & 0x4000) {
            a = move_ea(d, (w >> 8) & 0x3F, &imm, &iv);
        } else {
            a = (uint16_t)((w >> 8) & 0x3F);
        }
        if (pre && !write) {
            src = reg_read(d, code);
        }
        if (write) {
            reg_write(d, code, mem_read(d, DSP56K_P, a));
        } else if (!imm) {
            mem_write(d, DSP56K_P, a, src);
        } else {
            illegal(d);
            return;
        }
        d->cyc += 4;
        return;
    }
    case 0x8: case 0x9: {                               /* MOVEP (bit 14 set; else class II moves above) */
        int ps = (w >> 16) & 1 ? DSP56K_Y : DSP56K_X;
        uint16_t pp = (uint16_t)(0xFFC0 + (w & 0x3F));
        bool write = (w >> 15) & 1;
        unsigned kind = (w >> 6) & 3, f6 = (w >> 8) & 0x3F;
        if (kind == 0) {                                /* a register */
            if (!reg_valid(f6)) {
                illegal(d);
                return;
            }
            if (write) {
                mem_write(d, ps, pp, reg_read(d, f6));
            } else {
                reg_write(d, f6, mem_read(d, ps, pp));
            }
            d->cyc += 2;                                /* (4 clocks, data ALU registers too: [UM A-6, A-9]; the
                                                           family manual's 2 are later chips') */
            return;
        }
        int ms = kind == 1 ? DSP56K_P : (kind == 3 ? DSP56K_Y : DSP56K_X);
        bool imm;
        uint32_t iv;
        if (ea_reserved(f6)) {
            illegal(d);
            return;
        }
        uint16_t a = move_ea(d, f6, &imm, &iv);
        if (write) {
            uint32_t v = imm ? iv : mem_read(d, ms, a);
            mem_write(d, ps, pp, v);
        } else {
            if (imm) {
                illegal(d);
                return;
            }
            mem_write(d, ms, a, mem_read(d, ps, pp));
        }
        d->cyc += ms == DSP56K_P ? 4 : 2;
        return;
    }
    case 0xA: case 0xB:
        exec_bits(d, w);
        return;
    case 0xC: case 0xD:
        exec_jxxx(d, w);
        return;
    default:
        exec_jcc(d, w);
        return;
    }

}

/* The loop's end: after the instruction at LA with LF set [4.4 DO] */
static void loop_end(dsp56k_t *d)
{
    if (d->lc == 1) {
        d->sr = (uint16_t)((d->sr & ~DSP56K_LF) | (d->ssl[d->sp & 15] & DSP56K_LF));
        pull(d);
        d->la = d->ssh[d->sp & 15];
        d->lc = d->ssl[d->sp & 15];
        pull(d);
    } else {
        d->lc--;
        d->pc = d->ssh[d->sp & 15];
    }
}

/* The machine's SSI frames due now (dsp56k_ssi_frames()) */
static void frames(dsp56k_t *d)
{
    while (d->clk >= d->frame_next) {
        PS_COUNT(s_ps.frames[s_ps_where]);
        d->frame(d->bus.ctx);
        uint64_t s = d->frame_step + d->frame_frac;
        d->frame_frac = (uint32_t)s;
        d->frame_next += s >> 32;
    }
}

void dsp56k_ssi_frames(dsp56k_t *d, void (*frame)(void *ctx), uint64_t next, uint64_t period_q32)
{
    d->frame = frame;
    d->frame_next = frame ? next : UINT64_MAX;
    d->frame_step = period_q32 ? period_q32 : 1ull << 32;
    d->attn = true;
}

/* Those due while RESET is held: dropped (the SSI can't take them), the
 * next a period on */
static void drop_frames(dsp56k_t *d)
{
    if (d->clk >= d->frame_next) {
        uint32_t p = (uint32_t)(d->frame_step >> 32);
        d->frame_next = d->clk + (p ? p : 1);
    }
}

void dsp56k_ssi_frames_due(dsp56k_t *d)
{
    if (d->in_reset) {
        drop_frames(d);
    } else {
        PS_WHERE(ps_where(d));
        frames(d);
    }
}

/* The next event a run stops at: the SCI timer's tick, the SSI's frame */
static inline uint64_t next_event(const dsp56k_t *d)
{
    return d->next_timer < d->frame_next ? d->next_timer : d->frame_next;
}

/* The SCI timer and other timed events up to now */
static void events(dsp56k_t *d)
{
    while (d->clk >= d->next_timer) {
        d->pending |= 1u << SRC_SCI_TIMER;
        d->next_timer += sci_timer_period(d);
    }
}

/* After an instruction, both paths: a one-instruction loop's time, the DO
 * loop's end (LA: the last word of a two-word one too) */
static inline void after(dsp56k_t *d, uint16_t at, uint32_t w, uint8_t vec_word)
{
    if (d->spin) {
        /* a loop of one instruction that nothing inside a run can end (dsp56k.h):
           to the next event, the run's end or the SCI timer, unless an interrupt
           would be taken first */
        d->spin = false;
        uint64_t to = d->until < next_event(d) ? d->until : next_event(d);
        if (to > d->clk && d->cyc && !vec_word && arbitrate(d) < 0) {
            uint64_t n = (to - d->clk + d->cyc - 1) / d->cyc;  /* (whole turns of the loop) */
            d->clk += n * d->cyc;
            d->insns += (uint32_t)n;
        }
    }
    if (!vec_word && (d->sr & (DSP56K_LF | DSP56K_T))) {
        if ((d->sr & DSP56K_LF) && (uint16_t)(d->la - at) < 2 && (uint16_t)(d->la - at) < (uint16_t)(d->pc - at) &&
            d->pc == (uint16_t)(at + dsp56k_insn_words(w))) {
            loop_end(d);
        }
        if (d->sr & DSP56K_T) {
            d->pending |= 1u << SRC_TRACE;              /* (the instruction that set T too) */
            d->attn = true;
        }
    }
}

/* ======================================================================
 * The short way's decoded words: the parallel moves' common forms (with a
 * valid data ALU operation) by their own code, the rest by execute(). Each
 * does what execute() does: the moves' sources read and Rn updated, the
 * ALU, then the moves' writes
 * ====================================================================== */

enum { H_EXEC, H_NONE, H_IMM, H_REG, H_UPD, H_EA, H_XY, H_L, H_XR, H_MOVEP, H_NOP, H_C0, H_MOVEC, H_BITS, H_JXXX,
       H_JCC,
       /* H_EA's commonest forms by their own code: register indirect without
          extra clocks ((Rn)-Nn (Rn)+Nn (Rn)- (Rn)+ (Rn)), absolute (the next
          word) and short absolute (aa), each to a register (LD) or from one (ST) */
       H_EAR_LD, H_EAR_ST, H_EAA_LD, H_EAA_ST, H_EAS_LD, H_EAS_ST,
       /* MOVEP with an on-chip peripheral (X:$FFC0-$FFFF): to or from X:/Y:
          memory by register indirect without extra clocks (PM), a register (PR) */
       H_MOVEP_PM, H_MOVEP_PR,
       /* JCLR/JSET #n on X:/Y: aa, pp or register indirect without extra clocks */
       H_JBIT,
       /* MOVEC to or from M0-M7: #xx, aa, absolute, immediate or register
          indirect without extra clocks */
       H_MOVEC_M,
       /* JMP JSR Jcc JScc to an absolute address or by register indirect
          without extra clocks */
       H_JEA };

/* The forms that never jump nor make a long interrupt: the PC just past them */
#define H_STRAIGHT (1u << H_NONE | 1u << H_IMM | 1u << H_REG | 1u << H_UPD | 1u << H_EA | 1u << H_XY | \
                    1u << H_L | 1u << H_XR | 1u << H_MOVEP | 1u << H_NOP | 1u << H_EAR_LD | 1u << H_EAR_ST | \
                    1u << H_EAA_LD | 1u << H_EAA_ST | 1u << H_EAS_LD | 1u << H_EAS_ST | 1u << H_MOVEP_PM | \
                    1u << H_MOVEP_PR | 1u << H_MOVEC_M)

/* alu()'s reserved operations (it returns false for them) */
static inline bool alu_valid(unsigned op)
{
    unsigned jjj = (op >> 4) & 7, k = op & 0xF;
    if ((op & 0x80) || jjj > 1) {
        return true;
    }
    unsigned code = (jjj << 3) | (op & 7);
    return !(code == 0x04 || code == 0x0D || (code == 0x00 && (k & 8)));
}

/* How w runs: w | H_* << 24 */
static uint32_t decode(uint32_t w)
{
    unsigned top = w >> 20, h = H_EXEC;
    if (w == 0) {
        h = H_NOP;
    } else if (top == 0 && (((w >> 16) & 0xF) <= 0x7 || ((w >> 16) & 0xF) >= 0xA)) {
        /* (the rest of $00-$0F but MOVEP and class II: execute()'s own cases) */
        static const uint8_t by_b19_16[16] = { H_C0, H_EXEC, H_EXEC, H_EXEC, H_EXEC, H_MOVEC, H_EXEC, H_EXEC,
                                               H_EXEC, H_EXEC, H_BITS, H_BITS, H_JXXX, H_JXXX, H_JCC, H_JCC };
        h = by_b19_16[(w >> 16) & 0xF];
        unsigned form = (w >> 14) & 3, f6 = (w >> 8) & 0x3F;
        if (((w >> 16) & 0xF) == 0xA && form != 3 && (w & 0x80) && (w & 0x1F) <= 23 &&
            (form != 1 || (f6 >> 3) <= 4)) {
            h = H_JBIT;                                 /* (JCLR/JSET, not JSCLR/JSSET: bits 19-16 $B) */
        }
        if ((((w >> 16) & 0xF) == 0xA || ((w >> 16) & 0xF) == 0xB) && form == 3 && (w & 0x80) &&
            ((w & 0xF0) == 0xA0 || (w & 0xFF) == 0x80) && (f6 == 0x30 || (f6 >> 3) <= 4)) {
            h = H_JEA;                                  /* (exec_bits()'s first case) */
        }
        if (((w >> 16) & 0xF) == 0x5 && (w & 0x3F) >= 0x20 && (w & 0x3F) <= 0x27) {
            bool ld = (w >> 15) & 1;
            if ((w & 0x80) ? !(w & 0x40) : !(w & 0x4000) || (f6 >> 3) <= 4 || f6 == 0x30 || (f6 == 0x34 && ld)) {
                h = H_MOVEC_M;
            }
        }
    } else if (top == 0 && ((w >> 16) & 0xE) == 0x8 && (w & 0x4000)) {  /* MOVEP */
        unsigned kind = (w >> 6) & 3, f6 = (w >> 8) & 0x3F;
        bool write = (w >> 15) & 1;
        if (kind == 0 ? reg_valid(f6) : !ea_reserved(f6) && !(f6 == 0x34 && !write)) {
            h = H_MOVEP;
            if (!(w & 0x10000) && kind >= 2 && (f6 >> 3) <= 4) {
                h = H_MOVEP_PM;
            } else if (!(w & 0x10000) && kind == 0) {
                h = H_MOVEP_PR;
            }
        }
    } else if (top != 0 && alu_valid(w & 0xFF)) {
        if (top == 2 || top == 3) {
            if ((w >> 18) & 7 || top == 3) {               /* I: #xx,D */
                unsigned code = (w >> 16) & 0x1F;
                h = reg_valid(code) ? H_IMM : H_EXEC;
            } else {
                unsigned e = (w >> 13) & 0x1F, dd = (w >> 8) & 0x1F;
                if (e == 0 && dd == 0) {
                    h = H_NONE;
                } else if (e == 2) {
                    h = (w >> 13) == 0x102 ? H_UPD : H_EXEC;  /* U: (Rn)+ ... */
                } else if (reg_valid(e) && reg_valid(dd)) {
                    h = H_REG;                              /* R: S,D */
                }
            }
        } else if (top == 1) {                              /* X:R, R:Y */
            unsigned ea = (w >> 8) & 0x3F;
            bool write = (w >> 15) & 1;
            if (!ea_reserved(ea) && !(ea == 0x34 && !write)) {
                h = H_XR;
            }
        } else if (top == 4 && !(w & 0x40000)) {           /* L: */
            unsigned ea = (w >> 8) & 0x3F;
            bool eaf = (w & 0x4000) != 0;
            if (!(eaf && (ea_reserved(ea) || ea == 0x34))) {
                h = H_L;
            }
        } else if (top >= 4 && top <= 7) {                  /* X:/Y: */
            unsigned ea = (w >> 8) & 0x3F, code = ((w >> 17) & 0x18) | ((w >> 16) & 7);
            bool write = (w >> 15) & 1, eaf = (w & 0x4000) != 0;
            if (reg_valid(code) && !(eaf && ea_reserved(ea)) && !(eaf && !write && ea == 0x34)) {
                h = H_EA;
                if (!eaf) {
                    h = write ? H_EAS_LD : H_EAS_ST;
                } else if ((ea >> 3) <= 4) {
                    h = write ? H_EAR_LD : H_EAR_ST;
                } else if (ea == 0x30) {
                    h = write ? H_EAA_LD : H_EAA_ST;
                }
            }
        } else if (top >= 8) {
            h = H_XY;
        }
    }
    return (w & W24) | (uint32_t)h << 24;
}

static inline unsigned op_index(const dsp56k_t *d, uint16_t pc)
{
    return (pc ^ (pc >> 9)) & d->ops_mask;              /* (with the full table: one entry an address) */
}

/* Registers by their 5-bit codes ($04-$1F) with the commonest inline: Rn
 * and Nn; for writes the accumulators and X0 X1 Y0 Y1 too */
static inline __attribute__((always_inline)) uint32_t reg_read_q(dsp56k_t *d, unsigned code)
{
    if ((code & 0x30) == 0x10) {
        return (code & 8) ? d->n[code & 7] : d->r[code & 7];
    }
    if ((code & 0x3C) == 0x04) {
        switch (code & 3) {
        case 0: return (uint32_t)d->x0 & W24;
        case 1: return (uint32_t)d->x1 & W24;
        case 2: return (uint32_t)d->y0 & W24;
        default: return (uint32_t)d->y1 & W24;
        }
    }
    return reg_read(d, code);
}

static inline __attribute__((always_inline)) void reg_write_q(dsp56k_t *d, unsigned code, uint32_t v)
{
    if ((code & 0x30) == 0x10) {
        if (code & 8) {
            d->n[code & 7] = (uint16_t)v;
        } else {
            d->r[code & 7] = (uint16_t)v;
        }
    } else if ((code & 0x3E) == 0x0E) {
        int64_t s = align24(sx24(v));
        if (code & 1) {
            d->b.v = s;
        } else {
            d->a.v = s;
        }
    } else if ((code & 0x3C) == 0x04) {
        int32_t s = sx24(v);
        switch (code & 3) {
        case 0: d->x0 = s; break;
        case 1: d->x1 = s; break;
        case 2: d->y0 = s; break;
        default: d->y1 = s; break;
        }
    } else {
        reg_write(d, code, v);
    }
}

/* Register indirect MMM 000-100 ((Rn)-Nn (Rn)+Nn (Rn)- (Rn)+ (Rn)): the
 * address, Rn updated (as ea_addr()) */
static inline __attribute__((always_inline)) uint16_t ea_rn(dsp56k_t *d, unsigned mmm, unsigned rn)
{
    uint16_t a = d->r[rn];
    if (mmm != 4) {
        d->r[rn] = agu_update(d, (int)rn, (mmm & 2) ? 1 : d->n[rn], !(mmm & 1));
    }
    return a;
}

/* H_EAR_* H_EAA_* H_EAS_* (h a constant: each its own code) */
static inline __attribute__((always_inline)) void ea_move(dsp56k_t *d, uint32_t w, unsigned h)
{
    unsigned code = ((w >> 17) & 0x18) | ((w >> 16) & 7);
    int space = (int)((w >> 19) & 1);                   /* (DSP56K_X 0, DSP56K_Y 1) */
    bool ld = h == H_EAR_LD || h == H_EAA_LD || h == H_EAS_LD;
    uint32_t v = ld ? 0 : reg_read_q(d, code);          /* (read before Rn's update) */
    uint16_t a = h <= H_EAR_ST ? ea_rn(d, (w >> 11) & 7, (w >> 8) & 7) :
                 h <= H_EAA_ST ? (uint16_t)ext_word(d) : (uint16_t)((w >> 8) & 0x3F);
    if (ld) {
        v = mem_read(d, space, a);
    }
    if (w & 0xFF) {
        alu(d, w & 0xFF);                               /* ($00: no ALU operation) */
    }
    if (ld) {
        reg_write_q(d, code, v);
    } else {
        mem_write_q(d, space, a, v);
    }
}

/* The word w by its decoded form (e: its entry in ops; the PC already past
 * it), with every clock but the 2 each instruction takes (the caller's) */
static inline __attribute__((always_inline)) void exec_word(dsp56k_t *d, uint32_t *e, uint32_t w)
{
    if ((*e ^ w) & W24) {
        *e = decode(w);                                 /* (a fresh table's entries: W24, by execute()) */
    }
    switch (*e >> 24) {
    case H_NOP:
        break;
    case H_C0:
        exec_c0(d, w);
        break;
    case H_MOVEC:
        exec_movec(d, w);
        break;
    case H_BITS:
        exec_bits(d, w);
        break;
    case H_JXXX:
        exec_jxxx(d, w);
        break;
    case H_JCC:
        exec_jcc(d, w);
        break;
    case H_NONE:
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        break;
    case H_IMM: {
        unsigned code = (w >> 16) & 0x1F;
        uint32_t i = (w >> 8) & 0xFF;
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        reg_write_q(d, code, fraction_reg(code) ? i << 16 : i);
        break;
    }
    case H_REG: {
        uint32_t v = reg_read_q(d, (w >> 13) & 0x1F);
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        reg_write_q(d, (w >> 8) & 0x1F, v);
        break;
    }
    case H_UPD:
        ea_addr(d, ((w >> 11) & 3) << 3 | ((w >> 8) & 7));
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        break;
    case H_EA: {
        unsigned ea = (w >> 8) & 0x3F, code = ((w >> 17) & 0x18) | ((w >> 16) & 7);
        int space = (w >> 19) & 1 ? DSP56K_Y : DSP56K_X;
        bool write = (w >> 15) & 1, imm = false;
        uint32_t iv = 0, v = 0;
        bool pre = (w & 0x4000) && (ea >> 3) == 7;
        uint32_t src = write || pre ? 0 : reg_read_q(d, code);
        uint16_t a = (w & 0x4000) ? move_ea(d, ea, &imm, &iv) : (uint16_t)ea;
        if (write) {
            v = imm ? iv : mem_read(d, space, a);
        } else if (pre) {
            src = reg_read_q(d, code);
        }
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        if (write) {
            reg_write_q(d, code, v);
        } else {
            mem_write_q(d, space, a, src);
        }
        break;
    }
    case H_EAR_LD: ea_move(d, w, H_EAR_LD); break;
    case H_EAR_ST: ea_move(d, w, H_EAR_ST); break;
    case H_EAA_LD: ea_move(d, w, H_EAA_LD); break;
    case H_EAA_ST: ea_move(d, w, H_EAA_ST); break;
    case H_EAS_LD: ea_move(d, w, H_EAS_LD); break;
    case H_EAS_ST: ea_move(d, w, H_EAS_ST); break;
    case H_XY: {
        unsigned xrn = (w >> 8) & 7, yrn = ((w >> 13) & 3) | (xrn < 4 ? 4 : 0);
        unsigned xs = (w >> 18) & 3, ys = (w >> 16) & 3;
        unsigned xreg = xs < 2 ? 0x04 + xs : 0x0C + xs, yreg = ys < 2 ? 0x06 + ys : 0x0C + ys;   /* X0 X1 A B, Y0 Y1 A B */
        bool xw = (w >> 15) & 1, yw = (w >> 22) & 1;
        uint16_t xa = xy_addr(d, (w >> 11) & 3, xrn);
        uint16_t ya = xy_addr(d, (w >> 20) & 3, yrn);
        if (on_port_a(d, DSP56K_X, xa) && on_port_a(d, DSP56K_Y, ya)) {
            d->cyc += 2;                                /* (as execute()) */
        }
        uint32_t xv = xw ? mem_read(d, DSP56K_X, xa) : reg_read_q(d, xreg);
        uint32_t yv = yw ? mem_read(d, DSP56K_Y, ya) : reg_read_q(d, yreg);
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        if (xw) {
            reg_write_q(d, xreg, xv);
        } else {
            mem_write_q(d, DSP56K_X, xa, xv);
        }
        if (yw) {
            reg_write_q(d, yreg, yv);
        } else {
            mem_write_q(d, DSP56K_Y, ya, yv);
        }
        break;
    }
    case H_L: {
        unsigned ea = (w >> 8) & 0x3F, lll = ((w >> 17) & 4) | ((w >> 16) & 3);
        bool write = (w >> 15) & 1, imm;
        uint32_t iv, hi, lo;
        uint16_t a = (w & 0x4000) ? move_ea(d, ea, &imm, &iv) : (uint16_t)ea;
        if (on_port_a(d, DSP56K_X, a) && on_port_a(d, DSP56K_Y, a)) {
            d->cyc += 2;
        }
        if (write) {
            hi = mem_read(d, DSP56K_X, a);
            lo = mem_read(d, DSP56K_Y, a);
        } else {
            l_read(d, lll, &hi, &lo);
        }
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        if (write) {
            l_write(d, lll, hi, lo);
        } else {
            mem_write_q(d, DSP56K_X, a, hi);
            mem_write_q(d, DSP56K_Y, a, lo);
        }
        break;
    }
    case H_XR: {
        unsigned ea = (w >> 8) & 0x3F;
        bool write = (w >> 15) & 1, imm;
        uint32_t iv, v, sv;
        unsigned reg, dreg;
        int space;
        uint16_t a;
        if (!(w & 0x4000)) {                            /* X:R: ff X0 X1 A B, S2 A/B -> Y0/Y1 */
            unsigned f = (w >> 18) & 3;
            reg = f < 2 ? 0x04 + f : 0x0C + f;
            dreg = (w & 0x10000) ? 0x07 : 0x06;
            sv = acc_read24(d, (w >> 17) & 1);
            space = DSP56K_X;
        } else {                                        /* R:Y: S1 A/B -> X0/X1, ff Y0 Y1 A B */
            unsigned f = (w >> 16) & 3;
            reg = f < 2 ? 0x06 + f : 0x0C + f;
            dreg = (w & 0x40000) ? 0x05 : 0x04;
            sv = acc_read24(d, (w >> 19) & 1);
            space = DSP56K_Y;
        }
        a = move_ea(d, ea, &imm, &iv);
        v = write ? (imm ? iv : mem_read(d, space, a)) : reg_read_q(d, reg);
        if (w & 0xFF) {
            alu(d, w & 0xFF);                           /* ($00: no ALU operation) */
        }
        if (write) {
            reg_write_q(d, reg, v);
        } else {
            mem_write_q(d, space, a, v);
        }
        reg_write_q(d, dreg, sv);
        break;
    }
    case H_MOVEP: {
        int ps = (w >> 16) & 1 ? DSP56K_Y : DSP56K_X;
        uint16_t pp = (uint16_t)(0xFFC0 + (w & 0x3F));
        bool write = (w >> 15) & 1;
        unsigned kind = (w >> 6) & 3, f6 = (w >> 8) & 0x3F;
        if (kind == 0) {                                /* a register */
            if (write) {
                mem_write_q(d, ps, pp, reg_read_q(d, f6));
            } else {
                reg_write_q(d, f6, mem_read(d, ps, pp));
            }
            d->cyc += 2;
            break;
        }
        int ms = kind == 1 ? DSP56K_P : (kind == 3 ? DSP56K_Y : DSP56K_X);
        bool imm;
        uint32_t iv;
        uint16_t a = move_ea(d, f6, &imm, &iv);
        if (write) {
            mem_write_q(d, ps, pp, imm ? iv : mem_read(d, ms, a));
        } else {
            mem_write_q(d, ms, a, mem_read(d, ps, pp));
        }
        d->cyc += ms == DSP56K_P ? 4 : 2;
        break;
    }
    case H_MOVEP_PM: {                                  /* (as H_MOVEP: X:$FFxx is never a mapped page) */
        uint16_t pp = (uint16_t)(0xFFC0 + (w & 0x3F));
        int ms = (w >> 6) & 1 ? DSP56K_Y : DSP56K_X;
        uint16_t a = ea_rn(d, (w >> 11) & 7, (w >> 8) & 7);
        if (w & 0x8000) {
            periph_write(d, pp, mem_read(d, ms, a));
        } else {
            mem_write_q(d, ms, a, periph_read(d, pp));
        }
        d->cyc += 2;
        break;
    }
    case H_MOVEP_PR: {
        uint16_t pp = (uint16_t)(0xFFC0 + (w & 0x3F));
        unsigned f6 = (w >> 8) & 0x3F;
        if (w & 0x8000) {
            periph_write(d, pp, reg_read_q(d, f6));
        } else {
            reg_write_q(d, f6, periph_read(d, pp));
        }
        d->cyc += 2;
        break;
    }
    case H_JBIT: {                                      /* (as exec_bits()) */
        unsigned form = (w >> 14) & 3, f6 = (w >> 8) & 0x3F;
        int space = (w >> 6) & 1 ? DSP56K_Y : DSP56K_X;
        uint16_t addr = form == 0 ? (uint16_t)f6 : form == 2 ? (uint16_t)(0xFFC0 + f6) : ea_rn(d, f6 >> 3, f6 & 7);
        uint32_t v = mem_read(d, space, addr);
        uint16_t target = (uint16_t)ext_word(d);
        d->cyc += 2;
        if (((v >> (w & 0x1F)) & 1) == ((w >> 5) & 1)) {
            d->spin = target == (uint16_t)(d->pc - 2) && space == DSP56K_X && addr >= 0xFFC0;
            jump(d, target);
        }
        break;
    }
    case H_JEA: {                                       /* (as exec_bits()) */
        unsigned f6 = (w >> 8) & 0x3F;
        uint16_t target = f6 == 0x30 ? (uint16_t)ext_word(d) : ea_rn(d, f6 >> 3, f6 & 7);
        d->cyc += 2;
        if (!(w & 0x20) || cond(d, w & 0xF)) {          /* (JMP/JSR: $80; Jcc/JScc: $Ac) */
            if (w & 0x10000) {
                jsr(d, target);
            } else {
                d->spin = !(w & 0x20) && target == (uint16_t)(d->pc - (f6 == 0x30 ? 2 : 1));
                jump(d, target);
            }
        }
        break;
    }
    case H_MOVEC_M: {                                   /* (as exec_movec()) */
        unsigned mi = w & 7, f6 = (w >> 8) & 0x3F;
        if (w & 0x80) {                                 /* #xx */
            d->m[mi] = (uint16_t)((w >> 8) & 0xFF);
            break;
        }
        int space = (w >> 6) & 1 ? DSP56K_Y : DSP56K_X;
        uint16_t a;
        if (!(w & 0x4000)) {
            a = (uint16_t)f6;                           /* aa */
        } else if (f6 == 0x34) {
            d->m[mi] = (uint16_t)ext_word(d);           /* #xxxx */
            break;
        } else if (f6 == 0x30) {
            a = (uint16_t)ext_word(d);
        } else {
            a = ea_rn(d, f6 >> 3, f6 & 7);
        }
        if (w & 0x8000) {
            d->m[mi] = (uint16_t)mem_read(d, space, a);
        } else {
            mem_write_q(d, space, a, d->m[mi]);
        }
        break;
    }
    case H_EXEC:
        d->cyc -= 2;                                    /* (execute() counts them) */
        execute(d, w);
        break;
    default:
        __builtin_unreachable();                        /* (decode() gives only the H_* above) */
    }
}

/* An instruction's first word at P:at, d->cyc started with its 2 clocks and
 * the fetch's wait states */
static inline __attribute__((always_inline)) uint32_t fetch_first(dsp56k_t *d, uint16_t at)
{
    uint32_t *p = d->fpage[at >> 8];
    if (p) {
        d->cyc = 2u + d->fws[at >> 8];
        return p[at & 255];
    }
    d->cyc = 2;
    return slow_read(d, DSP56K_P, at);
}

/* One instruction the short way (at the PC; no arbitration, no vector), the
 * clock in clk (d->clk too); ops and mask: d's (the caller's copies). Not
 * counted in insns: the caller's */
static inline __attribute__((always_inline)) uint64_t run_one(dsp56k_t *d, uint64_t clk, uint32_t *ops,
                                                              uint32_t mask)
{
    uint16_t at = d->pc;
    uint32_t w = fetch_first(d, at);
    d->pc = (uint16_t)(at + 1);
    exec_word(d, &ops[(at ^ (at >> 9)) & mask], w);
    clk += d->cyc;
    d->clk = clk;
    if (d->spin || (d->sr & (DSP56K_LF | DSP56K_T))) {
        after(d, at, w, 0);
        clk = d->clk;                                   /* (a spin's time) */
    }
    return clk;
}

/* One step the whole way: OMR's delays, the SCI timer, arbitration, WAIT,
 * the idle wait, REP, a vector's words, trace. The attention it leaves:
 * whatever needs this path again (an interrupt taken: the next arbitration) */
static int step(dsp56k_t *d)
{
    if (d->in_reset) {
        return 0;
    }
    uint64_t start = d->clk;
    bool taken = false, none = false;                   /* (an interrupt taken; arbitration found none) */
    if (d->clk >= d->frame_next && !d->in_vector) {
        PS_WHERE(DSP56K_PS_F_STEP);
        frames(d);                                      /* (the SSI's frame: never between a vector's words) */
    }
again:
    d->attn = false;
    if (d->omr_data_delay && --d->omr_data_delay == 0) {
        build_pages(d, true, false);
    }
    if (d->omr_fetch_delay && --d->omr_fetch_delay == 0) {
        build_pages(d, false, true);
    }
    events(d);
    /* interrupts between instructions (not in REP, not between a vector's words) */
    if (!d->in_vector && !d->rep_count) {
        int src = arbitrate(d);
        none = src < 0;
        if (src >= 0) {
            take_interrupt(d, src);
            taken = true;
        } else if (d->wait_state) {
            /* WAIT/STOP: to the next event or the run's end */
            uint64_t to = d->until > d->clk ? d->until : d->clk + 2;
            if (next_event(d) < to) {
                to = next_event(d);
            }
            d->clk = to > d->clk ? to : d->clk + 2;
            d->attn = true;
            return (int)(d->clk - start);
        } else if (d->idle_clk && d->pc == d->idle_pc) {
            /* a machine's waiting loop (dsp56k_idle_until()): its turns pass */
            if (d->clk >= d->idle_clk || d->a.v != d->idle_a) {
                d->idle_clk = 0;                        /* reached, or A changed: the loop runs */
            } else {
                uint64_t to = d->until < d->idle_clk ? d->until : d->idle_clk;
                if (next_event(d) < to) {
                    to = next_event(d);
                }
                if (to > d->clk) {
                    d->clk = to;
                    d->attn = true;
                    return (int)(d->clk - start);
                }
            }
        }
    }
    uint16_t at = d->pc;
    uint8_t vec_word = d->in_vector;
    d->cyc = 0;
    uint32_t w = fetch(d, d->pc);
    d->pc++;
    if (d->rep_count) {
        /* REP: this instruction run LC times, fetched once, uninterrupted */
        uint32_t n = d->rep_count;
        d->rep_count = 0;
        uint16_t next = d->pc;
        for (uint32_t i = 0; i < n; i++) {
            d->pc = next;
            if (d->reference) {
                execute(d, w);
            } else {
                d->cyc += 2;
                exec_word(d, &d->ops[op_index(d, at)], w);
            }
            d->lc = (uint16_t)(n - i - 1);
        }
        d->lc = d->rep_lc;
        d->insns += n;
    } else {
        if (d->reference) {
            execute(d, w);
        } else {
            d->cyc += 2;
            exec_word(d, &d->ops[op_index(d, at)], w);
        }
        d->insns++;
    }
    d->clk += d->cyc;
    after(d, at, w, vec_word);
    if (vec_word) {
        unsigned k = at & 31;                           /* (a vector word's length, remembered) */
        if (d->vec_w[k] != w || !d->vec_n[k]) {
            d->vec_w[k] = w;
            d->vec_n[k] = (uint8_t)dsp56k_insn_words(w);
        }
        if (d->vec_long || d->pc != (uint16_t)(at + d->vec_n[k])) {
            d->in_vector = 0;                           /* long, or a jump: no return here */
        } else if (vec_word == 1 && d->pc == (uint16_t)(d->vec_addr + 1)) {
            d->in_vector = 2;                           /* the second word next */
        } else {
            d->pc = d->vec_return;                      /* a fast interrupt's end */
            d->in_vector = 0;
        }
    }
    if (d->in_vector == 2) {
        goto again;                                     /* (a fast interrupt's second word: nothing between) */
    }
    if (taken || !none || d->in_vector || d->rep_count || d->wait_state || d->idle_clk || d->omr_data_delay ||
        d->omr_fetch_delay || (d->sr & DSP56K_T)) {
        d->attn = true;                                 /* (no arbitration in REP or a vector: the next) */
    }
    return (int)(d->clk - start);
}


int dsp56k_step(dsp56k_t *d)
{
    return step(d);
}

/* What step() does when nothing but an interrupt or the idle wait can need
 * the full step (dsp56k_run(): no vector or REP under way, no WAIT, OMR
 * delay, trace or SCI tick): arbitration once; an interrupt taken and a fast
 * one's two words run by their decoded forms (step() for the second when
 * the first left anything else to do); or the idle wait; or nothing, and the
 * short way goes on */
static void interrupts(dsp56k_t *d)
{
#ifdef DSP56K_PATHSTAT
    int ps_k = !PS_IDLE(d);
    s_ps.int_calls[ps_k]++;
#endif
    if (d->idle_clk && d->pc != d->idle_pc) {
        step(d);                                        /* (an idle wait declared, the loop elsewhere) */
        return;
    }
    for (;;) {
        d->attn = false;
        int src = arbitrate(d);
        if (src < 0) {
            if (d->idle_clk) {
                if (d->clk >= d->idle_clk || d->a.v != d->idle_a) {
                    d->idle_clk = 0;                    /* reached, or A changed: the loop runs */
                } else {
                    uint64_t to = d->until < d->idle_clk ? d->until : d->idle_clk;
                    if (next_event(d) < to) {
                        to = next_event(d);
                    }
                    d->clk = to;                        /* (to > clk: dsp56k_run()'s clk < until, next events) */
                    d->attn = true;
                }
            }
            return;
        }
        take_interrupt(d, src);
        PS_COUNT(s_ps.taken[ps_k]);
        d->attn = true;                                 /* (the next arbitration after it) */
        for (;;) {
            uint16_t at = d->pc;
            uint8_t vec_word = d->in_vector;
            uint32_t w = fetch_first(d, at);
            d->pc = (uint16_t)(at + 1);
            uint32_t *e = &d->ops[op_index(d, at)];
            exec_word(d, e, w);
            d->insns++;
            d->clk += d->cyc;
            d->spin = false;                            /* (as after(): no spin in a vector) */
            if (!((H_STRAIGHT >> (*e >> 24)) & 1)) {   /* (a word that may jump: as step()) */
                unsigned k = at & 31;
                if (d->vec_w[k] != w || !d->vec_n[k]) {
                    d->vec_w[k] = w;
                    d->vec_n[k] = (uint8_t)dsp56k_insn_words(w);
                }
                if (d->vec_long || d->pc != (uint16_t)(at + d->vec_n[k])) {
                    d->in_vector = 0;                   /* long, or a jump: no return here */
                    return;
                }
            }
            if (vec_word == 1 && d->pc == (uint16_t)(d->vec_addr + 1)) {
                d->in_vector = 2;                       /* the second word next */
                if (d->rep_count || d->wait_state || d->omr_data_delay || d->omr_fetch_delay ||
                    d->clk >= next_event(d)) {
                    step(d);                            /* (the second word as step() would: at once) */
                    return;
                }
                continue;
            }
            d->pc = d->vec_return;                      /* a fast interrupt's end */
            d->in_vector = 0;
            break;
        }
        /* the next arbitration at once, while still nothing else needs the
           full step and the run isn't over (as dsp56k_run() would) */
        if (d->clk >= d->until || d->rep_count || d->wait_state || d->omr_data_delay || d->omr_fetch_delay ||
            (d->sr & DSP56K_T) || d->clk >= next_event(d) || (d->idle_clk && d->pc != d->idle_pc)) {
            return;
        }
    }
}


/* The idle wait's frames (dsp56k_run() with the PC at a machine's waiting
 * loop, dsp56k_idle_until(): IRIX's hdsp.lod waits there between its rounds,
 * and ~85% of the SSI's frames come to it, each two fast interrupts: ~1,430
 * P4 clocks a frame through dsp56k_run() and interrupts(), 2026-12-14): what
 * they would do, frame after frame without going back to the run's loop,
 * while nothing but the SSI's requests is due and the fast interrupts' words
 * are a MOVEP between the SSI's data register (X:$FFEF) and X:/Y: memory by
 * register indirect, then a NOP or a move between a register and X:/Y:
 * memory by register indirect without an ALU operation (hdsp.lod's receive
 * and transmit), their memory on mapped pages (no bus callback: so between
 * two frames only those words change the requests, taking the SSI's away,
 * and nothing changes the run's end or the next event). The requests are
 * looked at in full once a frame, the SSI's flags between its interrupts.
 * Anything else (another request, other words or memory, the run's end, the
 * SCI timer's tick, a frame between a vector's words) goes on in
 * interrupts(), step() or dsp56k_run() as it would have */
/* An SSI vector as idle_frames() runs it, worked out at its first frame in
 * a call and its words compared again at each (2026-12-16: the forms
 * checked and the fields taken out of the words at every frame were ~40% of
 * its RISC-V instructions on the Tab5) */
typedef struct {
    const uint32_t *page;               /* the fetch page the words were read from (fpage[0]) */
    uint32_t w0, w1;
    uint8_t ok;
    uint8_t ipl;                        /* take_interrupt()'s level for the source */
    uint8_t rn0, mmm0, ms0, to_ssi;     /* the MOVEP: Rn, its mode, X/Y, memory to the SSI (else the SSI to memory) */
    uint8_t h1, rn1, mmm1, sp1, code1;  /* the second word: H_NOP, H_EAR_LD or H_EAR_ST; its Rn, mode, space,
                                           register */
} idle_vec_t;

/* The vector's words at `vec` checked as the forms idle_frames() takes (the
 * decoded forms brought up to date as exec_word() would); false: not one */
static bool idle_vec_plan(dsp56k_t *d, idle_vec_t *v, const uint32_t *p, uint16_t vec, int src)
{
    uint32_t w0 = p[vec], w1 = p[vec + 1];
    uint32_t *e0 = &d->ops[op_index(d, vec)], *e1 = &d->ops[op_index(d, (uint16_t)(vec + 1))];
    if ((*e0 ^ w0) & W24) {
        *e0 = decode(w0);
    }
    if ((*e1 ^ w1) & W24) {
        *e1 = decode(w1);
    }
    unsigned h1 = *e1 >> 24;
    if (*e0 >> 24 != H_MOVEP_PM || (w0 & 0x3F) != 0x2F ||
        !(h1 == H_NOP || ((h1 == H_EAR_LD || h1 == H_EAR_ST) && !(w1 & 0xFF)))) {
        v->ok = false;
        return false;
    }
    uint32_t bit = 1u << src;
    v->page = p;
    v->w0 = w0;
    v->w1 = w1;
    v->ipl = (uint8_t)((d->lvl[2] & bit) ? 2 : (d->lvl[1] & bit) ? 1 : (d->lvl[0] & bit) ? 0 : 3);
    v->rn0 = (uint8_t)((w0 >> 8) & 7);
    v->mmm0 = (uint8_t)((w0 >> 11) & 7);
    v->ms0 = (uint8_t)((w0 >> 6) & 1 ? DSP56K_Y : DSP56K_X);
    v->to_ssi = (uint8_t)((w0 >> 15) & 1);
    v->h1 = (uint8_t)h1;
    v->rn1 = (uint8_t)((w1 >> 8) & 7);
    v->mmm1 = (uint8_t)((w1 >> 11) & 7);
    v->sp1 = (uint8_t)((w1 >> 19) & 1);
    v->code1 = (uint8_t)(((w1 >> 17) & 0x18) | ((w1 >> 16) & 7));
    v->ok = true;
    return true;
}

static void idle_frames(dsp56k_t *d)
{
    const uint32_t ssi = 1u << SRC_SSI_RX | 1u << SRC_SSI_TX;
    idle_vec_t iv[2];                                   /* RX's and TX's */
    iv[0].ok = iv[1].ok = false;
    for (;;) {
        /* (as at interrupts()'s start, the PC at the waiting loop) */
        uint32_t r = requests(d);
        if (r & LEVEL3_SOURCES) {
            interrupts(d);                              /* (arbitrate()'s first) */
            return;
        }
        if (r && d->lvl_ipr != d->ipr) {
            levels(d);                                  /* (as arbitrate(): only with a request) */
            iv[0].ok = iv[1].ok = false;                /* (their levels) */
        }
        unsigned mask = (d->sr >> 8) & 3;
        uint32_t open = (mask <= 2 ? d->lvl[2] : 0) | (mask <= 1 ? d->lvl[1] : 0) | (mask == 0 ? d->lvl[0] : 0);
        if (r & open & ~ssi) {
            interrupts(d);                              /* (another source arbitrate() would see) */
            return;
        }
        uint64_t ev = next_event(d);                    /* (until the next frame: nothing below moves it) */
        for (;;) {
            /* the SSI's requests (requests()'s; no overrun or underrun can
               come before the next frame) at a level the mask lets through:
               RX and TX share the SSI's level, RX first (first_in_order()) */
            uint32_t c = 0;
            if ((d->ssi.crb & SSI_RIE) && (d->ssi.sr & SSISR_RDF)) {
                c = 1u << SRC_SSI_RX;
            }
            if ((d->ssi.crb & SSI_TIE) && (d->ssi.sr & SSISR_TDE)) {
                c |= 1u << SRC_SSI_TX;
            }
            c &= open;
            d->attn = false;
            if (!c) {
                break;
            }
            int src = (c & 1u << SRC_SSI_RX) ? SRC_SSI_RX : SRC_SSI_TX;
            /* the vector's words: the forms above on mapped pages, else
               interrupts() takes it */
            uint16_t vec = (uint16_t)(src * 2);
            const uint32_t *p = d->fpage[0];
            if (!p) {
                interrupts(d);
                return;
            }
            idle_vec_t *v = &iv[src == SRC_SSI_TX];
            uint32_t w0 = p[vec], w1 = p[vec + 1];
            if ((!v->ok || v->page != p || v->w0 != w0 || v->w1 != w1) && !idle_vec_plan(d, v, p, vec, src)) {
                interrupts(d);
                return;
            }
            /* the first word's address and Rn after it (ea_rn()'s), the
               second's; both on mapped pages */
            unsigned rn0 = v->rn0, mmm0 = v->mmm0;
            uint16_t a0 = d->r[rn0], r0 = mmm0 == 4 ? a0 :
                          agu_update(d, (int)rn0, (mmm0 & 2) ? 1 : d->n[rn0], !(mmm0 & 1));
            uint32_t *m0 = v->to_ssi ? d->rpage[v->ms0][a0 >> 8] : d->wpage[v->ms0][a0 >> 8];
            if (!m0) {
                interrupts(d);
                return;
            }
            unsigned h1 = v->h1;
            uint16_t a1 = 0;
            uint32_t *m1 = NULL;
            if (h1 != H_NOP) {
                a1 = v->rn1 == rn0 ? r0 : d->r[v->rn1];
                m1 = h1 == H_EAR_LD ? d->rpage[v->sp1][a1 >> 8] : d->wpage[v->sp1][a1 >> 8];
                if (!m1) {
                    interrupts(d);
                    return;
                }
            }
            /* take_interrupt()'s */
            PS_COUNT(s_ps.fast);
            d->vec_ipl = v->ipl;
            d->pending &= ~(1u << src);
            d->vec_return = d->pc;
            d->vec_addr = vec;
            d->vec_long = false;
            d->wait_state = 0;
            d->attn = true;
            unsigned fws = d->fws[0];
            /* the first word (H_MOVEP_PM's code, the SSI's data register as
               periph_read() and periph_write() take it) */
            d->in_vector = 1;
            d->pc = (uint16_t)(vec + 1);
            d->cyc = 2u + fws;
            d->r[rn0] = r0;
            if (v->to_ssi) {
                page_waits(d, v->ms0, a0);
                d->ssi.tx = m0[a0 & 255] & W24;
                d->ssi.sr &= (uint8_t)~(SSISR_TDE | SSISR_TUE);
            } else {
                uint32_t x = d->ssi.rx;
                d->ssi.sr &= (uint8_t)~(SSISR_RDF | SSISR_ROE);
                page_waits(d, v->ms0, a0);
                m0[a0 & 255] = x & W24;
            }
            d->cyc += 2;
            d->insns++;
            d->clk += d->cyc;
            d->spin = false;
            d->in_vector = 2;
            if (d->clk >= ev) {                         /* (REP, WAIT, OMR's delays: none, as before) */
                step(d);                                /* (the second word as step() would: at once) */
                return;
            }
            /* the second word (ea_move()'s, no ALU operation: the register
               read before Rn's update, written after) */
            d->pc = (uint16_t)(vec + 2);
            d->cyc = 2u + fws;
            if (h1 != H_NOP) {
                unsigned rn1 = v->rn1, mmm1 = v->mmm1;
                uint32_t x = h1 == H_EAR_ST ? reg_read_q(d, v->code1) : 0;
                if (mmm1 != 4) {
                    d->r[rn1] = agu_update(d, (int)rn1, (mmm1 & 2) ? 1 : d->n[rn1], !(mmm1 & 1));
                }
                page_waits(d, v->sp1, a1);
                if (h1 == H_EAR_LD) {
                    reg_write_q(d, v->code1, m1[a1 & 255]);
                } else {
                    m1[a1 & 255] = x & W24;
                }
            }
            d->insns++;
            d->clk += d->cyc;
            d->spin = false;
            d->pc = d->vec_return;                      /* a fast interrupt's end */
            d->in_vector = 0;
            if (d->clk >= d->until || d->clk >= ev) {
                return;                                 /* (as interrupts(): the rest these words can't change) */
            }
        }
#ifdef DSP56K_PATHSTAT
        if (r & ssi) {
            s_ps.masked++;
        }
#endif
        /* interrupts()'s idle wait, then dsp56k_run()'s loop: the next
           frame, and back here as its loop would come */
        if (d->clk >= d->idle_clk || d->a.v != d->idle_a) {
            d->idle_clk = 0;                            /* reached, or A changed: the loop runs */
            return;
        }
        uint64_t to = d->until < d->idle_clk ? d->until : d->idle_clk;
        if (ev < to) {
            to = ev;
        }
        d->clk = to;
        d->attn = true;
        if (d->clk >= d->until || d->clk < d->frame_next || d->in_reset || d->clk >= d->next_timer) {
            return;
        }
        PS_WHERE(DSP56K_PS_F_IDLE);
        frames(d);
        if (d->in_reset) {
            return;
        }
    }
}

/* The short way: instructions while nothing needs the full step, up to the
 * run's end or the SCI timer's tick (attn: the machine's dsp56k_end_run()
 * too) */
static void run_fast(dsp56k_t *d)
{
#ifdef DSP56K_JIT
    if (d->jit) {
        jit_run(d);                                     /* (the translator's blocks where it has them) */
        return;
    }
#endif
    uint64_t stop = d->until < next_event(d) ? d->until : next_event(d), clk = d->clk;
    uint32_t *ops = d->ops, mask = d->ops_mask, n = 0;
    do {
        clk = run_one(d, clk, ops, mask);
        n++;
    } while (!d->attn && clk < stop);
    d->insns += n;
}

int dsp56k_fast_step(dsp56k_t *d)
{
    uint64_t start = d->clk;
    run_one(d, start, d->ops, d->ops_mask);
    d->insns++;
    return (int)(d->clk - start);
}

/* The run: the full step while anything needs it (attn, the SCI timer's
 * tick), else the short way: no interrupt can be due until something sets
 * attn (dsp56k.h) */
void dsp56k_run(dsp56k_t *d)
{
#ifdef DSP56K_PATHSTAT
    uint32_t ps_run = ps_clock();
    s_ps.runs++;
#endif
    d->attn = true;                                     /* (the machine may have changed anything) */
    while (d->clk < d->until) {
        if (d->clk >= d->frame_next && !d->in_reset && !d->in_vector) {
            PS_WHERE(ps_where(d));
            PS_TIME(DSP56K_PS_C_FRAMES, frames(d));     /* (the SSI's frame: as the machine between runs) */
        }
        if (d->attn || d->clk >= d->next_timer) {
            if (d->in_reset) {
                d->clk = d->until;
                drop_frames(d);
                break;
            }
            if (!d->in_vector && !d->rep_count && !d->wait_state && !d->omr_data_delay && !d->omr_fetch_delay &&
                !(d->sr & DSP56K_T) && d->clk < d->next_timer && !d->reference) {
                if (d->idle_clk && d->pc == d->idle_pc) {
                    PS_TIME(DSP56K_PS_C_INT_IDLE, idle_frames(d));  /* (the idle wait and its frames) */
                } else {
                    PS_TIME(DSP56K_PS_C_INT, interrupts(d));        /* (the common case: interrupts) */
                }
            } else {
                PS_TIME(DSP56K_PS_C_STEP, step(d));
            }
        } else {
            PS_TIME(DSP56K_PS_C_FAST, run_fast(d));
        }
    }
#ifdef DSP56K_PATHSTAT
    s_ps.clocks[DSP56K_PS_C_RUN] += (uint32_t)(ps_clock() - ps_run);
#endif
}

/* ======================================================================
 * Instruction lengths (for the vector logic and the disassembler)
 * ====================================================================== */

static bool ea_ext(unsigned mmmrrr)
{
    return (mmmrrr & 0x3B) == 0x30;                     /* absolute, immediate (110rrr else: reserved) */
}

int dsp56k_insn_words(uint32_t w)
{
    unsigned top = w >> 20;
    if (top >= 8) {
        return 1;                                       /* XY moves */
    }
    if (top == 1 || (top >= 4 && top <= 7)) {
        bool eamode = top == 1 || (w & 0x4000);
        return eamode && ea_ext((w >> 8) & 0x3F) ? 2 : 1;
    }
    if (top == 2 || top == 3) {
        return 1;
    }
    unsigned b = (w >> 16) & 0xF;
    switch (b) {
    case 0x5:                                           /* MOVEC (#xx: bit 7) */
        return !(w & 0x80) && (w & 0x4000) && ea_ext((w >> 8) & 0x3F) ? 2 : 1;
    case 0x7:                                           /* MOVEM (ea: bit 7 set) */
        return (w & 0x4000) && ea_ext((w >> 8) & 0x3F) ? 2 : 1;
    case 0x6:
        if (w & 0x20) {                                 /* REP */
            return !(w & 0x80) && ((w >> 14) & 3) == 1 && ea_ext((w >> 8) & 0x3F) ? 2 : 1;
        }
        return 2;
    case 0x8: case 0x9:
        if (!(w & 0x4000)) {                            /* class II moves (register indirect only) */
            return 1;
        }
        return ((w >> 6) & 3) != 0 && ea_ext((w >> 8) & 0x3F) ? 2 : 1;
    case 0xA: case 0xB: {
        unsigned form = (w >> 14) & 3;
        if (form == 3 && (w & 0x80)) {
            return ea_ext((w >> 8) & 0x3F) ? 2 : 1;
        }
        bool jbit = form == 3 ? (w & 0x40) == 0 : (w & 0x80) != 0;
        if (jbit) {
            return 2;
        }
        return form == 1 && ea_ext((w >> 8) & 0x3F) ? 2 : 1;
    }
    default:
        return 1;
    }
}

#ifdef DSP56K_JIT
#define DSP56K_JIT_HERE
#include "dsp56k_jit.c"
#else
uint32_t dsp56k_jit_state_bytes(void)
{
    return 0;
}

bool dsp56k_jit_init(dsp56k_t *d, void *state, void *code, uint32_t code_bytes)
{
    (void)d;
    (void)state;
    (void)code;
    (void)code_bytes;
    return false;
}

void dsp56k_jit_stats(const dsp56k_t *d, dsp56k_jit_stats_t *st)
{
    (void)d;
    memset(st, 0, sizeof(*st));
}

int dsp56k_jit_step(dsp56k_t *d)
{
    (void)d;
    return -1;
}
#endif

#ifdef DSP56K_PATHSTAT
/* Where the core is as a frame comes (dsp56k_pathstat_t's frames) */
static int ps_where(const dsp56k_t *d)
{
    if (PS_IDLE(d)) {
        return DSP56K_PS_F_IDLE;
    }
    if (d->wait_state) {
        return DSP56K_PS_F_WAIT;
    }
#ifdef DSP56K_JIT
    if (d->jit) {
        const jit_page_t *pg = d->jit->page[d->pc >> 8];
        if (pg && pg->blk[d->pc & 255].entry) {
            return DSP56K_PS_F_EDGE;
        }
    }
#endif
    return DSP56K_PS_F_OUT;
}
#endif
