/*
 * runcheck: dsp56k_run() against dsp56k_step() on a reference core
 * (dsp56k.h's `reference`: execute() for every word). The run takes a short
 * way while nothing can make an interrupt due (`attn`), its words (and the
 * step's) by their decoded forms. Random programs (random words at P:$0100,
 * random fast and long interrupt vectors (now and then a word of the SSI's),
 * random registers, IPR, SR, the
 * SSI and the SCI timer on, wait states) run both ways with the same
 * outside events at the same clocks (SSI words, IRQA/IRQB edges, NMI, host
 * writes and reads, the machine's idle wait at a loop head or the PC): every register, the stack, the peripherals' state and
 * all memory must come out the same.
 *
 *   runcheck [programs [seed]]
 *
 * Every 32nd a fixed program: a block entered from blocks made in two
 * scaling modes. Every fourth program has its SSI words as frames inside the core
 * (dsp56k_ssi_frames(): taken at the first instruction boundary at or past
 * each frame's clock either way) instead of outside events; the words sent
 * are compared too; half of those have hdsp.lod's SSI vectors (esp32sgi's
 * Indigo: fast interrupts at IPL 2, TIE and RIE on, now and then one of
 * them a long interrupt, a jump or a MOVEC, or rewritten by the machine;
 * a second word that loads a register, TX's MOVEP to TSR, the mask 3; the
 * variants by a hash of the seed: until 2026-12-14 by its bits 7 and up,
 * which the default run's seeds 1-300 never set). Half of those are
 * mostly the machine's idle wait (dsp56k.c's idle_frames()): long waits
 * where the PC is, the SCI timer on with a short period and a vector that
 * keeps SSISR (the order of its interrupt and the SSI's shows), half with
 * no host interface or IRQ requests, half with the SSI at IPL 0 below the
 * SCI's IPL 2, mask 0, and half with the frames on the timer's ticks.
 *
 * Every third program lies in external P: memory across a page's end (the
 * code memory: dsp56k_code_memory()), $0BC0-$0C40 in operating mode 0 or
 * $09C0-$0A40 in mode 3 (no internal P: RAM: the vectors and handlers
 * external too, the handlers at $0EC0): above $07FF, where an address no
 * longer fits a RISC-V immediate; its two pages also 8 pages down in P:
 * (some of its jumps go there) and at the same address in X:
 * (registers point there: data writes into the code), with the machine
 * writing words of it now and then (dsp56k_wrote()). Two of every 32 are
 * a fixed program there instead: a DO loop's chain back to its start, a
 * block whose last word's second word lies past the page's end, written
 * from another block through X: (its blocks must go; after a few times
 * the word is left out of blocks: code the program patches), interrupts
 * masked; it must chain (a chain that finds no block only leaves: right,
 * but slow).
 *
 * Y:$FF00-$FFFF go through the bus callbacks (the Indigo's way): a write to
 * $FFF0-$FFFF ends the run a few clocks on (dsp56k_end_run_at(), as the
 * Indigo's DMA does), where the machine writes the clock it sees into
 * Y:$0020-$0027; every other program writes there now and then.
 *
 * The "moves" programs (every other) have MOVECs of M0-M7 now and then
 * (#xx, #xxxx, to and from X:/Y: by register, absolute and short
 * absolute, to and from another register: Mn flipping between $FFFF and
 * small moduli, as the moves after them in a block use it) and L:, X: and
 * Y: moves at absolute addresses inside and outside (the BCR's waits).
 *
 * Built with DSP56K_JIT (runcheck_jit): the run's core has the translator
 * (dsp56k_jit.c, its code through rvjit's host/rvsim.c), the step's not;
 * and four fixed checks first: patch_check() (code the program patches),
 * baked_check() (a page a block writes by address, later code),
 * mtrack_check() (M0-M2 as a block's MOVECs set them: no word handed over),
 * vecdrop_check() (a fast interrupt writes code blocks were made from).
 * Both builds: idlebus_check() (the idle wait's fast interrupts with their
 * memory through the bus: one writing the IPR, one whose write raises IRQA).
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dsp56k.h"

typedef struct {
    dsp56k_t d;
    uint32_t x[65536], y[65536], p[65536];
    uint32_t frames;                                    /* (the SSI's frames from the core: count, TX hash) */
    uint64_t tx_hash;
    uint64_t due;                                       /* (bus_write()'s: the machine acts there, go()) */
    uint32_t acts;
    bool pend;
} inst_t;

static inst_t s_a, s_b;
static uint64_t s_rng;
#ifdef DSP56K_JIT
static void *s_jit_state, *s_jit_code;
#define JIT_CODE (1u << 20)
#endif

/* The run's core with the translator (DSP56K_JIT builds) */
static void jit_on(dsp56k_t *d)
{
#ifdef DSP56K_JIT
    if (!s_jit_state) {
        s_jit_state = malloc(dsp56k_jit_state_bytes());
        s_jit_code = aligned_alloc(128, JIT_CODE);
    }
    if (!dsp56k_jit_init(d, s_jit_state, s_jit_code, JIT_CODE)) {
        printf("runcheck: the translator didn't start\n");
        exit(1);
    }
#else
    (void)d;
#endif
}

static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 7;
    s_rng ^= s_rng << 17;
    return (uint32_t)(s_rng >> 16);
}

enum { EV_SLOT, EV_IRQA, EV_IRQB, EV_NMI, EV_HOST_W, EV_HOST_R, EV_IDLE, EV_POKE, EV_PPOKE };
typedef struct {
    uint64_t t;
    int kind;
    uint32_t a, b;
} ev_t;

#define MAX_EV 4096
static ev_t s_ev[MAX_EV];
static int s_nev;

static int ev_cmp(const void *x, const void *y)
{
    const ev_t *a = x, *b = y;
    return a->t < b->t ? -1 : a->t > b->t ? 1 : 0;
}

static bool s_ext;                                      /* (this program in external memory) */
static bool s_fixed;                                    /* (the fixed external program: no machine writes) */
static bool s_frames;                                   /* (this program's SSI words from the core) */
static bool s_hdsp;                                     /* (... with hdsp.lod's vectors, or one of setup()'s
                                                           variants) */
static bool s_idlerun;                                  /* (... mostly the machine's idle wait, the SCI timer on) */

/* A program's variants by a hash of its seed (the runs' seeds start at 1:
 * their high bits are all 0) */
static uint32_t variant(uint64_t seed)
{
    return (uint32_t)((seed * 0xD6E8FEB86659FD93ull) >> 32);
}
static uint16_t s_base;                                 /* (its first word: $0100, or $0BC0/$09C0 external) */

/* Y:$FF00-$FFFF: memory, but through the bus; a write to $FFF0-$FFFF ends
 * the run 1-64 clocks after the instruction's start */
static uint32_t bus_read(void *ctx, int space, uint16_t a)
{
    inst_t *s = ctx;
    return space == DSP56K_Y ? s->y[a] : space == DSP56K_X ? s->x[a] : s->p[a];
}

static void bus_write(void *ctx, int space, uint16_t a, uint32_t v)
{
    inst_t *s = ctx;
    (space == DSP56K_Y ? s->y : space == DSP56K_X ? s->x : s->p)[a] = v;
    if (space == DSP56K_Y && a >= 0xFFF0) {
        s->due = s->d.clk + s->d.cyc + 1 + (v & 63);
        s->pend = true;
        dsp56k_end_run_at(&s->d, s->due);
    }
}

static void setup(inst_t *s, uint64_t seed)
{
    s_rng = seed * 0x9E3779B97F4A7C15ull | 1;
    for (int i = 0; i < 8; i++) {
        rnd();
    }
    memset(s->x, 0, sizeof(s->x));
    memset(s->y, 0, sizeof(s->y));
    memset(s->p, 0, sizeof(s->p));
    dsp56k_t *d = &s->d;
    const dsp56k_bus_t bus = { .read = bus_read, .write = bus_write, .ctx = s };
    dsp56k_init(d, &bus);
    dsp56k_map(d, DSP56K_X, 0, 65536, s->x);
    dsp56k_map(d, DSP56K_Y, 0, 65536, s->y);
    dsp56k_map(d, DSP56K_P, 0, 65536, s->p);
    dsp56k_map(d, DSP56K_Y, 0xFF00, 256, NULL);
    s_ext = seed % 3 == 2 && seed % 32 != 9;
    bool mode3 = s_ext && seed % 2;
    s_fixed = s_ext && (seed % 32 == 17 || seed % 32 == 20);
    s_base = s_ext ? (mode3 ? 0x9C0 : 0xBC0) : 0x100;
    uint16_t pg = s_base & 0xFF00, hb = mode3 ? 0xEC0 : 0x1C0;     /* (its first page; the handlers) */
    if (s_ext) {                                        /* (its pages 8 pages down in P: and in X: too) */
        dsp56k_map(d, DSP56K_P, pg - 0x800u, 512, s->p + pg);
        dsp56k_map(d, DSP56K_X, pg, 512, s->p + pg);
        dsp56k_code_memory(d, s->p, 65536);
    }
    dsp56k_set_reset(d, false, mode3 ? 3 : 0);
    for (int i = 0; i < 65536; i++) {
        s->x[i] = rnd() & 0xFFFFFF;
        s->y[i] = rnd() & 0xFFFFFF;
    }
    for (int i = 0; i < 256; i++) {
        dsp56k_poke(d, DSP56K_X, (uint16_t)i, rnd() & 0xFFFFFF);
        dsp56k_poke(d, DSP56K_Y, (uint16_t)i, rnd() & 0xFFFFFF);
    }
    /* the vectors: a fast interrupt (two random words, or NOPs), or a long one
       (JSR to a handler: random words, RTI) */
    for (int v = 0; v < 32; v++) {
        uint16_t at = (uint16_t)(v * 2);
        unsigned k = rnd() % 4;
        if (k == 0) {
            uint16_t h = (uint16_t)(hb + (v % 4) * 16);
            dsp56k_poke(d, DSP56K_P, at, 0x0D0000 | h);     /* JSR h */
            dsp56k_poke(d, DSP56K_P, (uint16_t)(at + 1), 0);
            for (int i = 0; i < 6; i++) {
                dsp56k_poke(d, DSP56K_P, (uint16_t)(h + i), rnd() % 3 ? rnd() & 0xFFFFFF : 0);
            }
            dsp56k_poke(d, DSP56K_P, (uint16_t)(h + 6), 0x000004);  /* RTI */
        } else if (k == 1) {
            dsp56k_poke(d, DSP56K_P, at, 0);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(at + 1), 0);
        } else {
            /* (now and then the second word the SSI's: TX written, SSISR or RX read) */
            static const uint32_t ssi[3] = { 0x08CE2F, 0x084E2E, 0x084E2F };
            dsp56k_poke(d, DSP56K_P, at, rnd() & 0xFFFFFF);
            uint32_t w2 = rnd() % 2 ? rnd() & 0xFFFFFF : 0;
            if (rnd() % 4 == 0) {
                w2 = ssi[rnd() % 3];
            }
            dsp56k_poke(d, DSP56K_P, (uint16_t)(at + 1), w2);
        }
    }
    /* the program: random words, some of them a word repeated (loops), then back
       (every other program mostly parallel moves, polls and SSI writes: the
       translator's long blocks) */
    bool moves = (seed & 2) != 0;
    uint16_t base = s_base;
    for (int i = base; i < base + 0x80; i++) {
        uint32_t w = rnd() & 0xFFFFFF;
        if (moves && rnd() % 8) {
            w = (w & 0x0FFFFF) | (1 + rnd() % 15) << 20;   /* (a parallel move's top bits) */
        }
        switch (rnd() % 16) {
        case 0: w = 0x0C0000 | ((base + rnd() % 0x80) ^ (s_ext && rnd() % 3 == 0 ? 0x800 : 0)); break;  /* JMP back */
        case 1: w = 0x0600A0 | (rnd() % 8) << 8; break;                             /* REP #n */
        case 2: w = 0x060080 | (2 + rnd() % 4) << 8; break;                         /* DO #n,la */
        case 3: w = 0x0000B8 | (rnd() & 0xFF) << 8 | (rnd() % 2) << 6; break;       /* ANDI/ORI #,MR */
        case 4: w = 0x08F4BF; break;                                                /* MOVEP #,X:$FFFF */
        default: break;
        }
        if (moves && rnd() % 24 == 0 && i < base + 0x7F) {  /* (a write to the SSI's TX: MOVE A1,X:>$FFEF) */
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, 0x547000 | (rnd() % 2) << 16);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(i + 1), 0xFFEF);
            i++;
            continue;
        }
        if (moves && rnd() % 24 == 0 && i < base + 0x7F) {  /* (the run's end moved: MOVEP #>n,Y:<<$FFFx) */
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, 0x09F4B0 | rnd() % 16);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(i + 1), rnd() & 0xFFFFFF);
            i++;
            continue;
        }
        if (moves && rnd() % 24 == 0 && i < base + 0x7F) {  /* (a poll of a status register: JCLR/JSET #n,X:pp,*) */
            static const uint8_t pp[3] = { 0x2E, 0x29, 0x31 };     /* SSISR, HSR, SSR */
            w = 0x0A8080 | (uint32_t)pp[rnd() % 3] << 8 | (rnd() % 2) << 5 | rnd() % 8;
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, w);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(i + 1), (uint32_t)i);
            i++;
            continue;
        }
        if (moves && rnd() % 12 == 0 && i < base + 0x7F) {
            /* (a MOVEC of M0-M7: the moves after it in the block use the Mn it
               sets; or an L:, X: or Y: move at an absolute address: inside or
               outside, the BCR's wait states) */
            uint32_t mi = rnd() % 8, s = (rnd() % 2) << 6, ld = (rnd() % 2) << 15, ext = 0, code;
            bool two = true;
            uint16_t a = (uint16_t)(rnd() % 4 == 0 ? rnd() & 0x1FF : rnd() % 0xFF00);
            switch (rnd() % 8) {
            case 0: w = 0x0500A0 | (rnd() % 2 ? 0xFFu : rnd() % 16) << 8 | mi; two = false; break;   /* #xx,Mn */
            case 1: w = 0x05F420 | mi; ext = rnd() % 2 ? 0xFFFF : rnd() % 3 ? rnd() % 16 : rnd() & 0xFFFF; break;
            case 2: w = 0x054020 | ld | (rnd() % 0x28) << 8 | s | mi; two = false; break;  /* Mn,X/Y:(Rn)... or back */
            case 3: w = 0x057020 | ld | s | mi; ext = a; break;                            /* Mn,X/Y:>a or back */
            case 4: w = 0x050020 | ld | (rnd() % 64) << 8 | s | mi; two = false; break;   /* Mn,X/Y:<aa or back */
            case 5: w = 0x0440A0 | ld | (4 + rnd() % 0x24) << 8 | mi; two = false; break; /* Mn,reg or back */
            case 6: code = rnd() % 8; w = 0x407000 | ld | (code & 4) << 17 | (code & 3) << 16; ext = a; break;  /* L: */
            default:
                code = 4 + rnd() % 28;                                                     /* X: or Y: */
                w = (4 | code >> 3) << 20 | (rnd() % 2) << 19 | (code & 7) << 16 | ld | 0x7000;
                ext = a;
                break;
            }
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, w);
            if (two) {
                i++;
                dsp56k_poke(d, DSP56K_P, (uint16_t)i, ext);
            }
            continue;
        }
        dsp56k_poke(d, DSP56K_P, (uint16_t)i, w);
        if ((w & 0xFF00FF) == 0x060080) {                   /* DO: its LA a little further */
            i++;
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, (uint32_t)(i + 1) + rnd() % 4);
        } else if (w == 0x08F4BF) {
            i++;
            dsp56k_poke(d, DSP56K_P, (uint16_t)i, rnd() & 0xFFFF);
        }
    }
    dsp56k_poke(d, DSP56K_P, (uint16_t)(base + 0x80), 0x0C0000 | base);  /* JMP to its start */
    if (s_fixed) {
        /* (from a56) at the page's end e less 8: a DO loop of three NOPs (its
           end goes on at its start by a chain), NOP NOP, MOVE #>$10,A (its
           second word at e: the block's last), JCLR #0,X:<$00,e+3 (no block:
           the one before ends), ASL A, MOVE A1,X:e (into that word, through X:),
           JMP e-8 */
        uint16_t e = (uint16_t)(pg + 0x100);
        const uint32_t prog[16] = { 0x060280, e - 4u, 0, 0, 0, 0, 0, 0x56F400, 0x000010, 0x0A0080, e + 3u,
                                    0x200032, 0x547000, e, 0x0AF080, e - 8u };
        for (unsigned i = 0; i < 16; i++) {
            dsp56k_poke(d, DSP56K_P, (uint16_t)(e - 8 + i), prog[i]);
        }
        s_base = (uint16_t)(e - 8);
    }
    if (seed % 32 == 9) {
        /* one block entered from blocks made in two scaling modes (the
           translator's chains must look at the target's): MACR rounds by it */
        static const uint32_t prog[][2] = {
            { 0x100, 0x0B1000 }, { 0x101, 0x0A10A0 }, { 0x102, 0x000120 },  /* BCHG #0,X:<$10; JSET #0,X:<$10,$120 */
            { 0x103, 0x00F3B8 }, { 0x104, 0x0C0130 },                       /* ANDI #$F3,MR; JMP $130 */
            { 0x120, 0x0004F8 }, { 0x121, 0x0C0130 },                       /* ORI #$4,MR; JMP $130 */
            { 0x130, 0x2000D3 }, { 0x131, 0x2000D3 }, { 0x132, 0x0C0100 },  /* MACR Y0,X0,A (twice); JMP $100 */
        };
        for (unsigned i = 0; i < sizeof(prog) / sizeof(prog[0]); i++) {
            dsp56k_poke(d, DSP56K_P, (uint16_t)prog[i][0], prog[i][1]);
        }
    }
    d->pc = s_base;
    /* registers */
    dsp56k_set_acc(d, 0, ((int64_t)rnd() << 32 | rnd()) >> 8);
    dsp56k_set_acc(d, 1, ((int64_t)rnd() << 32 | rnd()) >> 8);
    d->x0 = (int32_t)(rnd() << 8) >> 8;
    d->x1 = (int32_t)(rnd() << 8) >> 8;
    d->y0 = (int32_t)(rnd() << 8) >> 8;
    d->y1 = (int32_t)(rnd() << 8) >> 8;
    for (int i = 0; i < 8; i++) {
        d->r[i] = (uint16_t)rnd();
        if (moves && rnd() % 4) {
            d->r[i] &= 0xFF;                            /* (the internal memories: the translator's own way) */
        }
        if (s_ext && rnd() % 4 == 0) {
            d->r[i] = (uint16_t)(s_base + rnd() % 0x80);    /* (X: there: the code) */
        }
        d->n[i] = (uint16_t)(rnd() % 4 ? rnd() % 8 : rnd());
        d->m[i] = rnd() % 4 ? 0xFFFF : (uint16_t)(rnd() % 64);
    }
    d->sr = (uint16_t)((rnd() % 4) << 8);                   /* the mask */
    if (s_fixed) {
        d->sr = 0x0300;                                     /* (the fixed program's own: no handler stops it) */
    }
    d->ipr = (uint16_t)rnd();
    /* the SSI: on, its interrupts as chosen; the SCI timer sometimes */
    d->pcc = 0x1F8 | (rnd() % 2 ? 7 : 0);
    d->ssi.crb = (uint16_t)(0x1000 | 0x2000 | (rnd() % 4) << 14);
    if (d->pcc & 7 && rnd() % 2) {
        d->sci.scr = 0x2000;
        d->sci.sccr = (uint16_t)(2 + rnd() % 16);
        d->next_timer = d->clk + 64u * (d->sci.sccr + 1);
    }
    d->pbc = rnd() % 2;
    d->hi.hcr = (uint8_t)(rnd() % 8);
    if (rnd() % 3 == 0) {
        dsp56k_set_bcr(d, (uint16_t)rnd());
    }
    s_hdsp = s_frames && (seed & 16) && !s_fixed;
    uint32_t hv = variant(seed);
    s_idlerun = s_hdsp && (hv & 1);
    if (s_hdsp) {
        /* hdsp.lod's SSI (esp32sgi's Indigo): its fast interrupts, RX
           MOVEP X:$FFEF,X:(R7)+ / NOP and TX MOVEP Y:(R3),X:$FFEF / MOVE
           N3,Y:(R3)+ (the exceptions' the same), at IPL 2 with TIE and RIE:
           half the programs one of them otherwise: RX a long interrupt,
           TX's second word a JMP or its first a MOVEC to M3, TX one
           two-word move; in the external programs at times R7 in X:'s
           alias of the code (the RX interrupt's write drops a block). And
           now and then a second word that loads a register (RX's MOVE
           X:(R0)+,X0, TX's MOVE Y:(R3)+,N3) or TX's MOVEP to TSR instead
           (dsp56k.c's idle_frames() takes the first, not the second), RX by
           (R7)+N7; the mask now and then 3 (the SSI's IPL 2 masked), TIE or
           RIE off, RX writing into the peripherals (X:$FFF8-$FFFF) or TX's
           moves through the bus (Y:$FFF0-$FFFF) */
        uint32_t vw[8] = { 0x085FAF, 0, 0x085FAF, 0, 0x08E3EF, 0x7B5B00, 0x08E3EF, 0x7B5B00 };
        uint16_t h = (uint16_t)(hb + 0x30);
        switch ((hv >> 1) % 8) {
        case 4:
            vw[0] = 0x0D0000 | h;                       /* JSR h: NOP, NOP, RTI */
            dsp56k_poke(d, DSP56K_P, h, 0);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(h + 1), 0);
            dsp56k_poke(d, DSP56K_P, (uint16_t)(h + 2), 0x000004);
            break;
        case 5: vw[5] = 0x0C0000 | s_base; break;        /* JMP base */
        case 6: vw[4] = 0x050FA3; break;                 /* MOVEC #$0F,M3 */
        case 7: vw[4] = 0x44F400; vw[5] = 0x123456; break;      /* MOVE #>$123456,X0 */
        default: break;
        }
        switch ((hv >> 4) % 4) {
        case 1: vw[5] = 0x7BDB00; break;                 /* MOVE Y:(R3)+,N3 */
        case 2: vw[4] = 0x08E3EE; break;                 /* MOVEP Y:(R3),X:$FFEE (TSR) */
        case 3: vw[1] = 0x44D800; break;                 /* MOVE X:(R0)+,X0 */
        default: break;
        }
        if ((hv >> 28) % 4 == 1) {
            vw[0] = vw[2] = 0x084FAF;                   /* MOVEP X:$FFEF,X:(R7)+N7 */
        }
        if (vw[5] == 0x7B5B00 && (hv >> 30) % 4 == 1) {
            vw[5] = vw[7] = 0x6B5B00;                   /* MOVE R3,Y:(R3)+ (read before the update) */
        } else if (vw[5] == 0x7B5B00 && (hv >> 30) % 4 == 2) {
            vw[5] = vw[7] = 0x6BDB00;                   /* MOVE Y:(R3)+,R3 (written after it) */
        }
        for (int i = 0; i < 8; i++) {
            dsp56k_poke(d, DSP56K_P, (uint16_t)(0x0C + i), vw[i]);
        }
        if (s_ext && (hv >> 6) % 2) {
            d->r[7] = (uint16_t)(s_base + (hv >> 8) % 0x80);
            d->m[7] = 0xFFFF;
        }
        d->ipr = (uint16_t)((d->ipr & ~0x3000u) | 0x3000u);
        d->ssi.crb |= 0xC000;
        switch ((hv >> 23) % 8) {                       /* (memory the vectors' words reach by the bus) */
        case 1: d->r[7] = 0xFFF8; d->m[7] = 7; break;  /* (RX writing into the peripherals, X:$FFF8-$FFFF) */
        case 2: d->r[3] = 0xFFF0; d->m[3] = 15; break; /* (TX's moves in Y:$FFF0-$FFFF: bus_write()) */
        default: break;
        }
        switch ((hv >> 26) % 4) {
        case 1: d->ssi.crb &= (uint16_t)~0x4000u; break; /* (TIE off) */
        case 2: d->ssi.crb &= (uint16_t)~0x8000u; break; /* (RIE off) */
        default: break;
        }
        d->sr = (uint16_t)((d->sr & ~0x0300u) | (uint16_t)((hv >> 15) % 8 == 0 ? 3u : (hv >> 7) % 3u) << 8);
        if (s_idlerun) {
            /* mostly idle waits (events()), the SCI timer's ticks among the
               frames (frames_on(): now and then on the same clocks) */
            d->pcc |= 7;
            if ((hv >> 21) % 2) {
                d->hi.hcr = 0;                          /* (no host interface's requests) */
                d->ipr &= ~0x003Fu;                     /* (IRQA and IRQB off) */
            }
            if ((hv >> 22) % 2) {
                d->ipr = (uint16_t)((d->ipr & ~0xF000u) | 0xD000u);  /* (the SSI at IPL 0, the SCI at 2: its
                                                                        timer before the SSI's words) */
                d->sr &= (uint16_t)~0x0300u;
            }
            d->sci.scr = 0x2000;
            dsp56k_poke(d, DSP56K_P, 0x1C, 0x085EAE);  /* (its vector MOVEP X:$FFEE,X:(R6)+ / NOP: SSISR
                                                           kept, so the order of the timer's and the SSI's
                                                           interrupts shows) */
            dsp56k_poke(d, DSP56K_P, 0x1D, 0);
            d->sci.sccr = (uint16_t)(2 + (hv >> 18) % 4);
            d->next_timer = d->clk + 64u * (d->sci.sccr + 1);
        }
    }
}

/* An SSI frame from the core: an RX word from the frame's number, the TX
 * word and flags hashed */
static void frame(void *ctx)
{
    inst_t *s = ctx;
    unsigned f;
    uint32_t n = s->frames++;
    uint32_t tx = dsp56k_ssi_slot(&s->d, (n * 0x9E3779u) & 0xFFFFFF, DSP56K_SSI_RX_VALID | (n % 4 ? 0 : DSP56K_SSI_FIRST),
                                  &f);
    s->tx_hash = (s->tx_hash ^ tx ^ (uint64_t)f << 24) * 0x100000001B3ull;
}


static void frames_on(inst_t *s, uint64_t seed)
{
    s->frames = 0;
    s->tx_hash = 0;
    if (s_frames) {
        s->d.bus.ctx = s;
        if (s_idlerun && (variant(seed) >> 20) % 2) {   /* (on the SCI timer's ticks) */
            dsp56k_ssi_frames(&s->d, frame, s->d.next_timer, (uint64_t)(64u * (s->d.sci.sccr + 1)) << 32);
        } else {
            dsp56k_ssi_frames(&s->d, frame, 100 + seed % 200,
                              ((uint64_t)(150 + seed % 120) << 32) | (uint32_t)(seed * 0x9E3779B9u));
        }
    }
}

static void events(uint64_t end)
{
    s_nev = 0;
    uint64_t t = 0;
    while (s_nev < MAX_EV - 8) {
        t += 150 + rnd() % 120;
        if (t >= end) {
            break;
        }
        uint32_t a = rnd() & 0xFFFFFF, b = rnd() % 4 == 0;
        if (!s_frames) {
            s_ev[s_nev++] = (ev_t){ t, EV_SLOT, a, b };
        }
        switch (rnd() % 24) {
        case 0: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_IRQA, rnd() % 2, 0 }; break;
        case 1: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_IRQB, rnd() % 2, 0 }; break;
        case 2: if (rnd() % 8 == 0 && !s_fixed) s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_NMI, 0, 0 }; break;
        case 3: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_HOST_W, rnd() % 8, rnd() & 0xFF }; break;
        case 4: s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_HOST_R, rnd() % 8, 0 }; break;
        case 11: case 12: case 13: case 14: case 15: case 16:
            if (s_idlerun) {                            /* (mostly where it is, long) */
                s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_IDLE, 0x10000, 1000 + rnd() % 3000 };
            }
            break;
        case 5: case 6: case 7:                         /* the machine's idle wait: a loop head or where it is */
            if (s_fixed) {
                break;                                  /* (the fixed program's A settles: a wait would pass its time) */
            }
            s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_IDLE, rnd() % 2 ? s_base + rnd() % 0x80 : 0x10000,
                                    rnd() % 3000 };
            break;
        case 9: case 10:                                /* (hdsp.lod's: TX's second word now a JMP, now back) */
            if (s_hdsp) {
                s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_PPOKE, 0x11, rnd() % 2 ? 0x0C0000u | s_base : 0x7B5B00 };
            }
            break;
        case 8:                                         /* the machine writes a word of the code */
            if (s_ext && !s_fixed) {
                uint32_t v = rnd() % 2 ? rnd() & 0xFFFFFF : rnd() % 2 ? 0 : 0x200013;     /* (NOP, CLR A) */
                s_ev[s_nev++] = (ev_t){ t + rnd() % 100, EV_POKE, s_base + rnd() % 0x81u, v };
            }
            break;
        default: break;
        }
    }
    qsort(s_ev, (size_t)s_nev, sizeof(s_ev[0]), ev_cmp);
}

static void apply(dsp56k_t *d, const ev_t *e)
{
    unsigned f;
    switch (e->kind) {
    case EV_SLOT: dsp56k_ssi_slot(d, e->a, DSP56K_SSI_RX_VALID | (e->b ? DSP56K_SSI_FIRST : 0), &f); break;
    case EV_IRQA: dsp56k_set_irqa(d, e->a != 0); break;
    case EV_IRQB: dsp56k_set_irqb(d, e->a != 0); break;
    case EV_NMI: dsp56k_nmi(d); break;
    case EV_HOST_W: dsp56k_host_write(d, (int)e->a, (uint8_t)e->b); break;
    case EV_IDLE: dsp56k_idle_until(d, e->a > 0xFFFF ? d->pc : (uint16_t)e->a, d->clk + e->b); break;
    case EV_PPOKE: dsp56k_poke(d, DSP56K_P, (uint16_t)e->a, e->b); break;
    case EV_POKE: {                                     /* (the machine's write: the core told) */
        uint32_t *p = ((inst_t *)(void *)d)->p;
        p[e->a] = e->b;
        dsp56k_wrote(d, &p[e->a], 1);
        break;
    }
    default: dsp56k_host_read(d, (int)e->a); break;
    }
}

/* By steps (each the whole way) or by runs, to the same event times */
static void go(dsp56k_t *d, uint64_t end, int by_steps)
{
    inst_t *s = (inst_t *)(void *)d;
    int i = 0;
    s->pend = false;
    s->acts = 0;
    while (d->clk < end) {
        if (s->pend && d->clk >= s->due) {              /* (the machine's act where the run ended: its clock) */
            s->pend = false;
            dsp56k_poke(d, DSP56K_Y, (uint16_t)(0x20 + (s->acts++ & 7)), (uint32_t)d->clk & 0xFFFFFF);
        }
        while (i < s_nev && s_ev[i].t <= d->clk) {
            apply(d, &s_ev[i++]);
        }
        d->until = i < s_nev && s_ev[i].t < end ? s_ev[i].t : end;
        if (by_steps) {
            while (d->clk < d->until) {
                dsp56k_step(d);
            }
        } else {
            dsp56k_run(d);
        }
    }
}

/* Everything but the page pointers and the attention flag */
/* The wait-state tables as kept, against tables built afresh from the OMR
 * and BCR now (nothing else reads them independently) */
static bool tables_stale(const dsp56k_t *d)
{
    static dsp56k_t t;
    t = *d;
    dsp56k_set_bcr(&t, t.bcr);
    return memcmp(t.dws, d->dws, sizeof(t.dws)) || memcmp(t.fws, d->fws, sizeof(t.fws)) || memcmp(t.pa, d->pa, sizeof(t.pa));
}

static const char *differs(void)
{
    static dsp56k_t a, b;
    a = s_a.d;
    b = s_b.d;
    size_t lo = offsetof(dsp56k_t, fpage), hi = offsetof(dsp56k_t, bus) + sizeof(a.bus);
    memset((char *)&a + lo, 0, hi - lo);
    memset((char *)&b + lo, 0, hi - lo);
    a.attn = b.attn = false;
    a.cyc = b.cyc = 0;                                  /* (an instruction's own: the translator's don't keep it) */
    a.reference = b.reference = false;                  /* (the reference's own flag) */
    a.ops = b.ops = NULL;                               /* (the decoded words: each run's own) */
    a.ops_mask = b.ops_mask = 0;
    memset(a.ops_own, 0, sizeof(a.ops_own));
    memset(b.ops_own, 0, sizeof(b.ops_own));
    memset(a.vec_w, 0, sizeof(a.vec_w));                /* (the vector words' lengths: a cache too) */
    memset(b.vec_w, 0, sizeof(b.vec_w));
    memset(a.vec_n, 0, sizeof(a.vec_n));
    memset(b.vec_n, 0, sizeof(b.vec_n));
    if (tables_stale(&s_b.d)) {
        return "the wait-state tables";
    }
    if (memcmp(&a, &b, sizeof(a))) {
        static char why[96];
        const char *pa = (const char *)&a, *pb = (const char *)&b;
        size_t k = 0;
        while (pa[k] == pb[k]) {
            k++;
        }
        snprintf(why, sizeof(why), "state at byte %zu (pc %04X/%04X clk %llu/%llu insns %u/%u)", k, a.pc, b.pc,
                 (unsigned long long)a.clk, (unsigned long long)b.clk, a.insns, b.insns);
        return why;
    }
    if (s_a.frames != s_b.frames || s_a.tx_hash != s_b.tx_hash) return "the SSI's frames";
    if (memcmp(s_a.x, s_b.x, sizeof(s_a.x))) return "X memory";
    if (memcmp(s_a.y, s_b.y, sizeof(s_a.y))) return "Y memory";
    if (memcmp(s_a.p, s_b.p, sizeof(s_a.p))) return "P memory";
    return NULL;
}

/* RUNCHECK_DEBUG=seed: the smallest end at which the two ways differ, and the
 * last instructions before it (by steps) */
static void debug(uint64_t seed)
{
    uint64_t full = 20000 + (seed % 5) * 20000, lo = 0, hi = full;
    while (hi - lo > 1) {
        uint64_t mid = (lo + hi) / 2;
        s_frames = (seed & 12) == 4;
        setup(&s_a, seed);
        s_a.d.reference = true;
        frames_on(&s_a, seed);
        events(full);
        setup(&s_b, seed);
        frames_on(&s_b, seed);
        jit_on(&s_b.d);
        go(&s_a.d, mid, 1);
        go(&s_b.d, mid, 0);
        if (differs()) {
            hi = mid;
        } else {
            lo = mid;
        }
    }
    printf("differs from end %llu\n", (unsigned long long)hi);
    {   /* the run's last calls */
        setup(&s_b, seed);
        frames_on(&s_b, seed);
        jit_on(&s_b.d);
        events(full);
        dsp56k_t *r = &s_b.d;
        int i = 0;
        while (r->clk < hi) {
            while (i < s_nev && s_ev[i].t <= r->clk) {
                if (r->clk + 400 > hi) printf("  run event %d (%u %u) at %llu\n", s_ev[i].kind, s_ev[i].a, s_ev[i].b, (unsigned long long)r->clk);
                apply(r, &s_ev[i++]);
            }
            r->until = i < s_nev && s_ev[i].t < hi ? s_ev[i].t : hi;
            uint64_t c0 = r->clk; uint16_t p0 = r->pc;
            dsp56k_run(r);
            if (r->clk + 400 > hi) printf("  run %llu..%llu (until %llu): pc %04X -> %04X vec %d idle %llu@%04X timer %llu pend %05X\n", (unsigned long long)c0, (unsigned long long)r->clk, (unsigned long long)r->until, p0, r->pc, r->in_vector, (unsigned long long)r->idle_clk, r->idle_pc, (unsigned long long)r->next_timer, r->pending);
        }
    }
    setup(&s_b, seed);
    frames_on(&s_b, seed);
    jit_on(&s_b.d);
    events(full);
    go(&s_b.d, hi, 0);
    setup(&s_a, seed);
    frames_on(&s_a, seed);
    s_a.d.reference = true;
    go(&s_a.d, lo > 300 ? lo - 300 : 0, 1);
    dsp56k_t *d = &s_a.d;
    int i = 0;
    while (i < s_nev && s_ev[i].t <= d->clk) {
        i++;
    }
    while (d->clk < hi) {
        while (i < s_nev && s_ev[i].t <= d->clk) {
            printf("  event %d (%u %u) at %llu\n", s_ev[i].kind, s_ev[i].a, s_ev[i].b, (unsigned long long)d->clk);
            apply(d, &s_ev[i++]);
        }
        d->until = i < s_nev && s_ev[i].t < hi ? s_ev[i].t : hi;
        char dis[64];
        dsp56k_disassemble(d, d->pc, dis, sizeof(dis));
        printf("  %6llu %04X %-36s SR %04X SP %02X LA %04X LC %04X vec %d rep %u pend %05X timer %llu\n",
               (unsigned long long)d->clk, d->pc, dis, d->sr, d->sp, d->la, d->lc, d->in_vector, d->rep_count,
               d->pending, (unsigned long long)d->next_timer);
        dsp56k_step(d);
    }
    printf("step: pc %04X clk %llu SR %04X SP %02X LA %04X LC %04X A %014llX B %014llX\n", s_a.d.pc,
           (unsigned long long)s_a.d.clk, s_a.d.sr, s_a.d.sp, s_a.d.la, s_a.d.lc,
           (unsigned long long)dsp56k_acc(&s_a.d, 0) & 0xFFFFFFFFFFFFFFull,
           (unsigned long long)dsp56k_acc(&s_a.d, 1) & 0xFFFFFFFFFFFFFFull);
    {
        const char *why = differs();
        printf("differs: %s\n", why ? why : "(nothing)");
        if (getenv("RUNCHECK_LIST")) {                  /* (P: words around an address) */
            unsigned a0 = (unsigned)strtoul(getenv("RUNCHECK_LIST"), NULL, 16);
            for (unsigned a = a0; a < a0 + 12; a++) {
                char dis[64];
                dsp56k_disassemble(&s_a.d, (uint16_t)a, dis, sizeof(dis));
                printf("  P:%04X %06X %s\n", a, dsp56k_peek(&s_a.d, DSP56K_P, (uint16_t)a), dis);
            }
        }
    }
    printf("run:  pc %04X clk %llu SR %04X SP %02X LA %04X LC %04X A %014llX B %014llX\n", s_b.d.pc,
           (unsigned long long)s_b.d.clk, s_b.d.sr, s_b.d.sp, s_b.d.la, s_b.d.lc,
           (unsigned long long)dsp56k_acc(&s_b.d, 0) & 0xFFFFFFFFFFFFFFull,
           (unsigned long long)dsp56k_acc(&s_b.d, 1) & 0xFFFFFFFFFFFFFFull);
}

/* idle_frames() (dsp56k.c) with a vector's memory through the bus: which 0,
 * RX writes into the IPR (X:$FFFF, R7's first) the value 0: the SSI's
 * requests off, its TX not taken in that frame; which 1, TX's first word
 * reads Y:(R2), its second writes Y:$FFF8 through the bus, whose callback
 * raises IRQA (an edge, IPL 2: a write to any of Y:$FF00-$FFFF), whose
 * vector keeps SSISR: taken before the next frame; which 2, TX's first word
 * by (R3)+ from Y:$FEFF, the last mapped word, its second by (R3) onto the
 * bus; which 3 (2026-12-16), RX's first word writes itself: mode 3, P:'s
 * first page external and X:$4000-$40FF its alias, RX MOVEP
 * X:$FFEF,X:(R7) with R7 at $400C and its words that MOVEP into Y:, so
 * from the second frame on RX writes Y:$400C; which 4, TX's second word
 * MOVE R3,Y:(R3)+ (R3 read before its update); which 5, MOVE Y:(R3)+,R3
 * (written after it). By steps on the reference core and by dsp56k_run(),
 * the idle wait at the PC all the time: 0 if they agree (differs()) */
static uint32_t ib_read(void *ctx, int space, uint16_t a)
{
    inst_t *i = ctx;
    return space == DSP56K_Y ? i->y[a] : space == DSP56K_X ? i->x[a] : i->p[a];
}

static void ib_write(void *ctx, int space, uint16_t a, uint32_t v)
{
    inst_t *i = ctx;
    if (space == DSP56K_Y && a >= 0xFF00) {
        dsp56k_set_irqa(&i->d, true);                   /* (the falling edge latched) */
        dsp56k_set_irqa(&i->d, false);
    }
    if (space == DSP56K_Y) {
        i->y[a] = v;
    }
}

static uint32_t s_ib_rx;                                /* (the RX words, 0: n * $10101) */

static void ib_frame(void *ctx)
{
    inst_t *i = ctx;
    unsigned f;
    uint32_t n = i->frames++;
    uint32_t rx = s_ib_rx ? s_ib_rx : n * 0x10101u & 0xFFFFFF;
    uint32_t tx = dsp56k_ssi_slot(&i->d, rx, DSP56K_SSI_RX_VALID | DSP56K_SSI_FIRST, &f);
    i->tx_hash = (i->tx_hash ^ tx ^ (uint64_t)f << 24) * 0x100000001B3ull;
}

static int idlebus_check(int which)
{
    inst_t *s[2] = { &s_a, &s_b };
    for (int k = 0; k < 2; k++) {
        inst_t *i = s[k];
        memset(i, 0, sizeof(*i));
        dsp56k_t *d = &i->d;
        const dsp56k_bus_t bus = { .read = ib_read, .write = ib_write, .ctx = i };
        dsp56k_init(d, &bus);
        dsp56k_map(d, DSP56K_X, 0, 65536, i->x);
        dsp56k_map(d, DSP56K_Y, 0, 65536, i->y);
        dsp56k_map(d, DSP56K_P, 0, 65536, i->p);
        dsp56k_map(d, DSP56K_Y, 0xFF00, 256, NULL);    /* (Y:$FFxx through the bus) */
        if (which == 3) {
            dsp56k_map(d, DSP56K_X, 0x4000, 256, i->p); /* (X:$4000-$40FF: P:'s first page) */
        }
        dsp56k_set_reset(d, false, which == 3 ? 3 : 0);
        if (which == 3) {
            dsp56k_set_bcr(d, 0);                       /* (no wait states: the vectors' words in time) */
        }
        uint32_t vw[8] = { 0x085FAF, 0, 0x085FAF, 0, 0x08E3EF, 0x7B5B00, 0x08E3EF, 0x7B5B00 };
        s_ib_rx = 0;
        if (which == 3) {
            vw[0] = vw[2] = 0x0867AF;                   /* MOVEP X:$FFEF,X:(R7) */
            s_ib_rx = 0x0867EF;                         /* (MOVEP X:$FFEF,Y:(R7)) */
        } else if (which == 4) {
            vw[5] = vw[7] = 0x6B5B00;                   /* MOVE R3,Y:(R3)+ */
        } else if (which == 5) {
            vw[5] = vw[7] = 0x6BDB00;                   /* MOVE Y:(R3)+,R3 */
            for (int a = 0x300; a < 0x400; a++) {
                i->y[a] = (uint32_t)(0x300 + (a * 7 + 3) % 0x100);    /* (R3 jumping about Y:$0300-$03FF) */
            }
        }
        if (which == 1) {
            vw[4] = vw[6] = 0x08E2EF;                   /* MOVEP Y:(R2),X:$FFEF */
            vw[5] = vw[7] = 0x7B6300;                   /* MOVE N3,Y:(R3) */
        } else if (which == 2) {
            vw[4] = vw[6] = 0x08DBEF;                   /* MOVEP Y:(R3)+,X:$FFEF */
            vw[5] = vw[7] = 0x7B6300;
        }
        for (int a = 0; a < 8; a++) {
            dsp56k_poke(d, DSP56K_P, (uint16_t)(0x0C + a), vw[a]);
        }
        dsp56k_poke(d, DSP56K_P, 0x08, 0x085EAE);       /* IRQA: MOVEP X:$FFEE,X:(R6)+ / NOP */
        dsp56k_poke(d, DSP56K_P, 0x100, 0x0C0100);      /* JMP $100 (the waiting loop) */
        d->ipr = 0x3007;                                /* (the SSI at IPL 2, IRQA at IPL 2 by edges) */
        d->sr = 0;
        d->pcc = 0x1F8;
        d->ssi.crb = 0xF000;                            /* (TE, RE, TIE, RIE) */
        d->r[6] = 0x0200;
        d->r[7] = which == 0 ? 0xFFFF : which == 3 ? 0x400C : 0x0400;  /* (0: RX's first word into the IPR: 0,
                                                                          frame 0's; 3: into itself) */
        d->r[2] = 0x0300;
        d->r[3] = which == 1 ? 0xFFF8 : which == 2 ? 0xFEFF : 0x0300;
        d->pc = 0x100;
        d->reference = k == 0;
        dsp56k_ssi_frames(d, ib_frame, 100, 150ull << 32);
        dsp56k_idle_until(d, 0x100, 1u << 30);
        if (k) {
            jit_on(d);
        }
    }
    s_nev = 0;
    go(&s_a.d, 6000, 1);
    go(&s_b.d, 6000, 0);
    if (which == 3 && (s_a.p[0x0C] != 0x0867EF || s_b.p[0x0C] != 0x0867EF || !s_a.y[0x400C])) {
        return 1;                                       /* (RX didn't write itself, or not into Y: after) */
    }
    return differs() != NULL || s_a.frames < 30;
}

#ifdef DSP56K_JIT
/* Words the program patches are left out of blocks; the machine's writes
 * leave none out: a loop at $0C00 (NOP NOP JMP), its middle word written by
 * the machine 20 times between runs, then a loop at $0C10 writing its own
 * MOVE's immediate through X: each turn (MOVE #>0,A; ADD X0,A; MOVE
 * A1,X:$0C11; JMP $0C10). The count it gave, or a negative one */
static int patch_check(void)
{
    static inst_t s;
    memset(&s, 0, sizeof(s));
    dsp56k_t *d = &s.d;
    dsp56k_init(d, NULL);
    dsp56k_map(d, DSP56K_X, 0, 65536, s.x);
    dsp56k_map(d, DSP56K_Y, 0, 65536, s.y);
    dsp56k_map(d, DSP56K_P, 0, 65536, s.p);
    dsp56k_map(d, DSP56K_X, 0xC00, 256, s.p + 0xC00);
    dsp56k_code_memory(d, s.p, 65536);
    dsp56k_set_reset(d, false, 0);
    d->sr = 0x0300;
    static const uint32_t prog[][2] = { { 0xC00, 0 }, { 0xC01, 0 }, { 0xC02, 0x0C0C00 },
                                        { 0xC10, 0x56F400 }, { 0xC11, 0 }, { 0xC12, 0x200040 },
                                        { 0xC13, 0x547000 }, { 0xC14, 0xC11 }, { 0xC15, 0x0C0C10 } };
    for (unsigned i = 0; i < sizeof(prog) / sizeof(prog[0]); i++) {
        dsp56k_poke(d, DSP56K_P, (uint16_t)prog[i][0], prog[i][1]);
    }
    d->x0 = 1;
    d->pc = 0xC00;
    jit_on(d);
    for (int i = 0; i < 20; i++) {
        d->until = d->clk + 500;
        dsp56k_run(d);
        s.p[0xC01] = 0;                                 /* (the machine's write: told) */
        dsp56k_wrote(d, &s.p[0xC01], 1);
    }
    dsp56k_jit_stats_t st;
    dsp56k_jit_stats(d, &st);
    if (st.rewritten || st.drops < 10) {
        return -1 - (int)st.rewritten;
    }
    d->pc = 0xC10;
    d->until = d->clk + 20000;
    dsp56k_run(d);
    dsp56k_jit_stats(d, &st);
    return s.p[0xC11] > 100 ? (int)st.rewritten : -100;  /* (it ran: the immediate counted up) */
}

/* A block that writes a page at an address of its own (MOVE X0,X:>$4010,
 * in a DO loop: made before the page is code) and the page's words then
 * taken as code (P:$4000, the same words through X:): the blocks must go
 * then (static_mem()'s `baked`), or the next writes there leave a stale
 * block (P:$4010 alternates ADD X0,A and SUB X0,A). The translator's run
 * against a core without it: 0 the same */
static int baked_check(void)
{
    static inst_t s[2];
    static const uint32_t prog[][2] = {
        { 0x100, 0x060480 }, { 0x101, 0x000104 },       /* DO #4,$104 */
        { 0x102, 0x447000 }, { 0x103, 0x004010 },       /* MOVE X0,X:>$4010 */
        { 0x104, 0x000000 },                            /* NOP */
        { 0x105, 0x0AF080 }, { 0x106, 0x004000 },       /* JMP >$4000 */
        { 0x4000, 0x208600 }, { 0x4001, 0x20A400 }, { 0x4002, 0x20C500 },  /* X0 and X1 swapped (through Y0) */
        { 0x4010, 0x000000 },                           /* (ADD X0,A or SUB X0,A: written there) */
        { 0x4011, 0x0C0100 } };                         /* JMP $100 */
    for (int k = 0; k < 2; k++) {
        inst_t *i = &s[k];
        memset(i, 0, sizeof(*i));
        dsp56k_t *d = &i->d;
        dsp56k_init(d, NULL);
        dsp56k_map(d, DSP56K_X, 0, 65536, i->x);
        dsp56k_map(d, DSP56K_Y, 0, 65536, i->y);
        dsp56k_map(d, DSP56K_P, 0, 65536, i->p);
        dsp56k_map(d, DSP56K_X, 0x4000, 256, i->p + 0x4000);
        dsp56k_code_memory(d, i->p, 65536);
        dsp56k_set_reset(d, false, 0);
        d->sr = 0x0300;
        for (unsigned n = 0; n < sizeof(prog) / sizeof(prog[0]); n++) {
            dsp56k_poke(d, DSP56K_P, (uint16_t)prog[n][0], prog[n][1]);
        }
        d->x0 = 0x200040;                               /* (ADD X0,A) */
        d->x1 = 0x200044;                               /* (SUB X0,A) */
        d->pc = 0x100;
        if (k) {
            jit_on(d);
        }
        for (int n = 0; n < 50; n++) {
            d->until = d->clk + 1000;
            dsp56k_run(d);
        }
    }
    dsp56k_jit_stats_t st;
    dsp56k_jit_stats(&s[1].d, &st);
    if (st.insns < 1000) {
        return -1;                                      /* (no blocks: nothing checked) */
    }
    return s[0].d.a.v != s[1].d.a.v || s[0].d.insns != s[1].d.insns || s[0].d.clk != s[1].d.clk;
}

/* hdsp.lod's RX fast interrupt (MOVEP X:$FFEF,X:(R7)+) writing through X:
 * into the code blocks were made from (192 ADD X0,A at P:$4000, R7 a
 * modulo-63 window inside them, the frames' words ADD and SUB X0,A by
 * turns; its TX one as well, or TDE keeps the TX interrupt due): those
 * blocks must go, or the next run of them has the old words. The
 * translator's run against a core without it: 0 the same */
static void vd_frame(void *ctx)
{
    inst_t *i = ctx;
    unsigned f;
    uint32_t n = i->frames++;
    dsp56k_ssi_slot(&i->d, n & 1 ? 0x200044 : 0x200040, DSP56K_SSI_RX_VALID | DSP56K_SSI_FIRST, &f);
}

static int vecdrop_check(void)
{
    static inst_t s[2];
    for (int k = 0; k < 2; k++) {
        inst_t *i = &s[k];
        memset(i, 0, sizeof(*i));
        dsp56k_t *d = &i->d;
        const dsp56k_bus_t bus = { .ctx = i };
        dsp56k_init(d, &bus);
        dsp56k_map(d, DSP56K_X, 0, 65536, i->x);
        dsp56k_map(d, DSP56K_Y, 0, 65536, i->y);
        dsp56k_map(d, DSP56K_P, 0, 65536, i->p);
        dsp56k_map(d, DSP56K_X, 0x4000, 256, i->p + 0x4000);
        dsp56k_code_memory(d, i->p, 65536);
        dsp56k_set_reset(d, false, 0);
        for (int a = 0; a < 192; a++) {
            dsp56k_poke(d, DSP56K_P, (uint16_t)(0x4000 + a), 0x200040);     /* ADD X0,A */
        }
        dsp56k_poke(d, DSP56K_P, 0x40C0, 0x0AF080);     /* JMP >$4000 */
        dsp56k_poke(d, DSP56K_P, 0x40C1, 0x004000);
        static const uint32_t vw[8] = { 0x085FAF, 0, 0x085FAF, 0, 0x08E3EF, 0x7B5B00, 0x08E3EF, 0x7B5B00 };
        for (int a = 0; a < 8; a++) {
            dsp56k_poke(d, DSP56K_P, (uint16_t)(0x0C + a), vw[a]);
        }
        d->ipr = 0x3000;                                /* (the SSI at IPL 2) */
        d->sr = 0;
        d->pcc = 0x1F8;
        d->ssi.crb = 0xF000;                            /* (TE, RE, TIE, RIE) */
        d->r[7] = 0x4040;
        d->m[7] = 62;                                   /* (63 words: each written with the other word next time) */
        d->m[3] = 0xBF;                                 /* (TX: Y:(R3) sent, as hdsp.lod's ring) */
        d->x0 = 1;
        d->pc = 0x4000;
        dsp56k_ssi_frames(d, vd_frame, 100, 150ull << 32);
        if (k) {
            jit_on(d);
        }
        for (int n = 0; n < 200; n++) {
            d->until = d->clk + 1000;
            dsp56k_run(d);
        }
    }
    dsp56k_jit_stats_t st;
    dsp56k_jit_stats(&s[1].d, &st);
    if (st.drops < 100) {
        return -1;                                      /* (no blocks dropped so: nothing checked) */
    }
    return s[0].d.a.v != s[1].d.a.v || s[0].d.insns != s[1].d.insns || s[0].d.clk != s[1].d.clk ||
           memcmp(s[0].p + 0x4000, s[1].p + 0x4000, 256 * sizeof(s[0].p[0]));
}

/* A block whose MOVECs set M0-M2 before moves use them, entered with other
 * values there (reset at its end): the moves run by the block's own code
 * (it expects what the MOVECs set: #>xxxx, #xx, from another Mn), no word
 * handed to the core. 0 if so */
static int mtrack_check(void)
{
    static inst_t s;
    memset(&s, 0, sizeof(s));
    dsp56k_t *d = &s.d;
    dsp56k_init(d, NULL);
    dsp56k_map(d, DSP56K_X, 0, 65536, s.x);
    dsp56k_map(d, DSP56K_Y, 0, 65536, s.y);
    dsp56k_map(d, DSP56K_P, 0, 65536, s.p);
    dsp56k_set_reset(d, false, 0);
    d->sr = 0x0300;
    static const uint32_t prog[] = {
        0x05F420, 0x00FFFF,                             /* MOVEC #>$FFFF,M0 */
        0x44D800,                                       /* MOVE X:(R0)+,X0 */
        0x0507A1,                                       /* MOVEC #$7,M1 */
        0x4ED900,                                       /* MOVE Y:(R1)+,Y0 */
        0x0462A1,                                       /* MOVEC M1,M2 */
        0x45DA00,                                       /* MOVE X:(R2)+,X1 */
        0x0505A0, 0x0503A1, 0x0509A2,                   /* MOVEC #$5,M0; #$3,M1; #$9,M2 */
        0x301000,                                       /* MOVE #$10,R0 (the internal X: RAM: no waits) */
        0x0C0100 };                                     /* JMP $100 */
    for (unsigned n = 0; n < sizeof(prog) / sizeof(prog[0]); n++) {
        dsp56k_poke(d, DSP56K_P, (uint16_t)(0x100 + n), prog[n]);
    }
    d->m[0] = 5;
    d->m[1] = 3;
    d->m[2] = 9;
    d->r[0] = 0x10;
    d->r[1] = 0x20;
    d->r[2] = 0x30;
    d->pc = 0x100;
    jit_on(d);
    for (int n = 0; n < 20; n++) {
        d->until = d->clk + 1000;
        dsp56k_run(d);
    }
    dsp56k_jit_stats_t st;
    dsp56k_jit_stats(d, &st);
    return st.insns < 1000 ? -1 : (int)st.helped;
}
#endif

int main(int argc, char **argv)
{
    if (getenv("RUNCHECK_DEBUG")) {
        debug(strtoull(getenv("RUNCHECK_DEBUG"), NULL, 0));
        return 0;
    }
    int n = argc > 1 ? atoi(argv[1]) : 300;
    int self = getenv("RUNCHECK_SELF") != NULL;         /* (the harness itself: steps both ways) */
    uint64_t seed0 = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    int bad = 0;
    uint64_t insns = 0, ints = 0;
#ifdef DSP56K_JIT
    dsp56k_jit_stats_t jst = { 0 };
#endif
#ifdef DSP56K_JIT
    {
        int r = patch_check();
        if (r != 1) {
            printf("  FAILED: patched code: %d words left out of blocks (1 expected; the machine's writes none)\n", r);
            bad++;
        }
        if ((r = baked_check()) != 0) {
            printf("  FAILED: a page written by host address, then code: %s\n", r < 0 ? "no blocks" : "differs");
            bad++;
        }
        if ((r = vecdrop_check()) != 0) {
            printf("  FAILED: a fast interrupt writing code blocks were made from: %s\n",
                   r < 0 ? "no blocks dropped" : "differs");
            bad++;
        }
        if ((r = mtrack_check()) != 0) {
            printf("  FAILED: M0-M2 set by MOVECs in the block: %d words handed to the core (0 expected)\n", r);
            bad++;
        }
    }
#endif
    for (int w = 0; w < 6; w++) {
        if (idlebus_check(w)) {
            static const char *const what[6] = { "writing the IPR", "writing through the bus (IRQA)",
                                                 "stepping onto the bus", "writing itself",
                                                 "storing its own Rn", "loading its own Rn" };
            printf("  FAILED: the idle wait's vector %s: %s\n", what[w], differs() ? differs() : "too few frames");
            bad++;
        }
    }
    for (int k = 0; k < n; k++) {
        uint64_t seed = seed0 + (uint64_t)k;
        uint64_t end = 20000 + (seed % 5) * 20000;
        s_frames = (seed & 12) == 4;
        setup(&s_a, seed);
        s_a.d.reference = !self;                        /* (execute() and the requests in full: the reference) */
        frames_on(&s_a, seed);
        events(end);
        setup(&s_b, seed);
        frames_on(&s_b, seed);
        if (seed & 1) {
            static uint32_t ops[DSP56K_OPS_FULL];
            dsp56k_set_ops(&s_b.d, ops);                /* (half the runs with a machine's full table) */
        }
        jit_on(&s_b.d);
        go(&s_a.d, end, 1);
        go(&s_b.d, end, self);
        const char *why = differs();
        insns += s_a.d.insns;
        ints += s_a.d.illegal_seen;
#ifdef DSP56K_JIT
        dsp56k_jit_stats_t st;
        dsp56k_jit_stats(&s_b.d, &st);
        if (!why && s_fixed && !self && (!st.runs || st.chained * 25 < st.runs * 9)) {
            /* (its DO loop goes on at its start by chains: 40-94% of its blocks' entries in 834 of these
               programs; 14-32% with the loop's chain lost. The right result, slowly) */
            why = "the fixed external program's chains under 36% of its entries (its DO loop's)";
        }
#endif
        if (why) {
            if (bad++ < 10) {
                printf("  FAILED: seed %llu: %s\n", (unsigned long long)seed, why);
            }
        }
#ifdef DSP56K_JIT
        jst.blocks += st.translations;
        jst.runs += st.runs;
        jst.insns += st.insns;
        jst.helped += st.helped;
        jst.chained += st.chained;
        jst.frames += st.frames;
        jst.drops += st.drops;
        jst.rewritten += st.rewritten;
#endif
    }
#ifdef DSP56K_JIT
    printf("runcheck: the translator made %u blocks, ran them %llu times (and %llu from blocks): %llu instructions "
           "(%llu by the core's code); %llu SSI frames inside blocks; %u dropped, %u words left out (patched)\n", jst.blocks,
           (unsigned long long)jst.runs, (unsigned long long)jst.chained, (unsigned long long)jst.insns,
           (unsigned long long)jst.helped, (unsigned long long)jst.frames, jst.drops, jst.rewritten);
#endif
    printf("runcheck: %d programs (%llu instructions), %d differ\n", n, (unsigned long long)insns, bad);
    return bad ? 1 : 0;
}
