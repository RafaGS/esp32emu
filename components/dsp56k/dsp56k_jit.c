/*
 * The DSP56001's translator (dsp56k.h, "The translator"): straight runs of
 * code in the internal P: RAM and the machine's code memory
 * (dsp56k_code_memory()) into RISC-V (RV32IM), for the ESP32-P4; the
 * host's tests run the same code through rvjit's host/rvsim.c. Included by
 * dsp56k.c in DSP56K_JIT builds: it calls the core's own functions.
 *
 * Blocks are kept by P: page (jit_page_t, from a pool, looked at when the
 * run first comes to the page): one where the fetch map has the internal
 * P: RAM or a whole page of the code memory, else none (`dead`: the
 * interpreter's). A page of the code memory taken so has the core's data
 * writes there the slow way from then on (jit_protect(): its write pages
 * NULL in every space that maps it, until the map, OMR or BCR changes), so
 * slow_write() drops the blocks made from a word written; the machine's own
 * writes there come through dsp56k_wrote(). The pages one host page gives
 * (P: aliases) are listed from hcode[]. A word the program itself writes
 * while blocks hold it, JIT_PATCHED times (code it patches: IRIX's hdsp.lod
 * sets the target of a JMP before each DMA), is left out of blocks from
 * then on (`rewritten`, until the map, OMR or BCR changes): a block ends
 * before it and the core runs it from memory.
 *
 * A block starts where the run comes to an address often enough (JIT_HOT)
 * and goes on while words can't jump (dsp56k.c's H_STRAIGHT forms but those
 * reaching SR, OMR, SP, the stack, LA or LC; MOVEC between M0-M7 and a
 * register, HX_MOVEC_R), to a DO loop's end (LA, as
 * the translation saw it), a plain JMP (its last word) or JIT_INSNS. Each
 * word is one of:
 *   - native: a parallel move's common forms (none, I, R, U, X:/Y: by
 *     register indirect with or without Nn and -(Rn), absolute, short
 *     absolute or immediate, XY, L: to or from A10 B10 X Y, X:R and R:Y)
 *     with its ALU operation (the commonest by code of their own, the rest
 *     through alu()); MOVEC to and from M0-M7 (#xx, #xxxx, short absolute,
 *     absolute, register indirect, another register: hdsp.lod's interrupt
 *     handlers save and restore them). An address the word holds is looked
 *     up as it's translated: a mapped page, its wait states counted then
 *     (static_mem(); port A's for L:). By register, before anything changes
 *     it checks what the fast way assumes: every memory page it touches
 *     mapped with no wait states (and for XY and L: off port A), Mn as the
 *     block expects it (x->m), no reverse carry; else the word runs by the
 *     core's code (jit_one()) from where it stands;
 *   - helped: jit_one(), the run's short way for that word, then the block
 *     goes on unless it left `attn` set.
 * Before each word but the first the block looks at the clocks left
 * (`budget`: the run's end, the SCI timer's tick or the SSI's frame, as
 * run_fast() stops), and leaves when none are, so a run stops where it
 * would without blocks; when only the SSI's frame stopped it, jit_more()
 * takes the frame there as dsp56k_run() would and the block goes on (a
 * TDE poll's spin too: 96,000 words a second needn't leave the code). A
 * block made for another scaling mode, or with LA inside it now (LF set),
 * isn't entered: dropped, it's made again.
 *
 * After its last word a block goes on by itself where the dispatcher would:
 * with LF set and LA in that word, the DO loop's end (LC counted down, on
 * at the loop's start, SSH; the last pass's restore by jit_loop_out());
 * then on to the block at the next address or the JMP's target, if there
 * is one the dispatcher would enter (made, this scaling mode, no LA inside
 * it but its last word), with clocks left; else it leaves. Its code's
 * cold paths (a check's failure, the clocks run out) lie in islands
 * between words, so the straight way runs straight.
 *
 * In the code: s0 the core, s1 the clocks left, s2 the E U N table for the
 * scaling mode (a block runs only in its own), s3 the fast pages (`fast`: X and Y, read and write,
 * a mapped page with no wait states as its host address less page x 1024,
 * so the address x 4 added gives the word's; else 0), s4 the core's pa
 * (XY and L: also off port A), s7-s8 a move's values, s9-s10 its host
 * addresses; the core's state stays in dsp56k_t (each word loads and
 * stores what it uses). Mn as the block expects it is checked, then its
 * arithmetic has constants (the core's Mn at the translation, or what a
 * MOVEC before it in the block set: a word entered with another Mn runs
 * the core's way). A block may be entered at any of its words. A block's exit
 * writes the PC and the instructions run (one leaving after a word for
 * attention takes a DO loop's end there first: jit_after()); the
 * dispatcher (jit_run()) adds the clocks from the run's start (jit_more()
 * moves it) and counts.
 *
 * Debugging: DSP56K_JIT_DUMP="prefix" writes each block's code to
 * prefix.<its P: address> (objdump -b binary -m riscv:rv32 -D).
 */
#ifndef DSP56K_JIT_HERE
/* (compiled on its own, as sdlemu's builds compile every .c of a core:
   nothing; dsp56k.c includes it) */
typedef int dsp56k_jit_not_alone;
#else
#include <stddef.h>
#ifdef DSP56K_JIT_DUMP
#include <stdio.h>
#endif
#define RV_LABELS   2048
#define RV_FIXUPS   4096
#include "rv.h"

#ifdef ESP_PLATFORM
#include "esp_cache.h"
#else
uint32_t rvsim_call2(uint32_t entry, uint32_t a0, uint32_t a1);
void rvsim_arena(const void *base, size_t size);
#endif

#define JIT_INSNS   64                      /* a block's words at most */
#define JIT_HOT     2                       /* an address's runs before it's translated */
#define JIT_ROOM    (48u * 1024)            /* the code space a translation wants left (a block is ~20 KB at most) */
#define JIT_POOL    64                      /* P: pages with blocks at a time (IRIX's hdsp.lod: 34) */
#define JIT_PATCHED 4                       /* the program's writes dropping blocks before a word is left out */

typedef struct {
    uint32_t entry;                         /* its code (0: none) */
    uint16_t last;                          /* its last word's address (the block: up to that word's end) */
    uint8_t scale;                          /* the scaling mode it was made for */
    uint8_t k0;                             /* a block's word entered within it: the words before */
} jit_block_t;

typedef struct jit_page {
    jit_block_t blk[256];                   /* by the address a block starts at (or is entered at) */
    uint8_t heat[256];                      /* runs of an address without a block (255: can't be one) */
    uint8_t covered[256];                   /* words some block was made from */
    uint8_t patched[256];                   /* blocks dropped by the program's own writes there (JIT_PATCHED) */
    uint32_t *host;                         /* its words (the fetch map's when it was taken) */
    struct jit_page *alias;                 /* the next page made from the same words of the code memory */
    uint16_t p;                             /* its P: page */
} jit_page_t;

struct dsp56k_jit {
    int32_t budget;                         /* the clocks a block may run (enter() reads it) */
    uint64_t clk0;                          /* the clock it was entered at */
    uint8_t *code, *top, *end;
    uint32_t enter, leave;                  /* the prologue (a0 the core, a1 a block) and epilogue */
    bool flush;                             /* everything to go at the next look between blocks */
    jit_page_t *page[DSP56K_PAGES];         /* by P: page (NULL: not looked at yet; &dead: no blocks there) */
    uint32_t pblk[DSP56K_PAGES];            /* the same as the code reads it: its blk's address (0: none) */
    jit_page_t *hcode[256];                 /* by page of the code memory: the P: pages taken from it */
    uint8_t rewritten[8192];                /* P: words the program writes itself (a bit each): out of blocks
                                               (kept until the map, OMR or BCR changes: jit_flush()) */
    uint8_t eun[3][2048];                   /* E U N (SR's bits) by bits 31-21 of a result's high word */
    uint32_t fast[4][256];                  /* X read, X write, Y read, Y write: a page with no wait states:
                                               its host address less page x 1024; 0 the slow way */
    uint8_t baked[2][256];                  /* X: and Y: pages some block writes at an address of its own
                                               (static_mem()) */
    dsp56k_t *d;
    dsp56k_jit_stats_t st;
    uint32_t chains;                        /* blocks gone on to from a block (the code counts; st.chained) */
    uint32_t npool;                         /* pool's pages taken */
    rv_t rv;
    jit_page_t dead;                        /* (no blocks, heat 255 everywhere) */
    jit_page_t pool[JIT_POOL];
};
typedef struct dsp56k_jit jit_t;

/* dsp56k_t's fields the code uses (each within one load's reach of s0,
 * checked at init) */
static int32_t o_a, o_b, o_x0, o_x1, o_y0, o_y1, o_r, o_n, o_m, o_pc, o_sr, o_insns, o_attn, o_la, o_lc, o_sp, o_ssh;

static inline uint32_t addr32(const void *p)
{
    return (uint32_t)(uintptr_t)p;
}

static inline bool imm12(int32_t v)
{
    return v >= -2048 && v <= 2047;
}

static void sync_code(void *p, size_t n)
{
#ifdef ESP_PLATFORM
    uintptr_t lo = (uintptr_t)p & ~(uintptr_t)127, hi = ((uintptr_t)p + n + 127) & ~(uintptr_t)127;
    esp_cache_msync((void *)lo, hi - lo, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_TYPE_DATA);
    esp_cache_msync((void *)lo, hi - lo, ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_TYPE_INST);
#else
    (void)p;
    (void)n;
#endif
}

static inline int32_t enter(jit_t *j, dsp56k_t *d, uint32_t entry)
{
#ifdef ESP_PLATFORM
    return ((int32_t (*)(dsp56k_t *, uint32_t))(uintptr_t)j->enter)(d, entry);
#else
    return (int32_t)rvsim_call2(j->enter, addr32(d), entry);
#endif
}

/* ======================================================================
 * Blocks: dropping them, the dispatcher
 * ====================================================================== */

/* The fast pages for the core's page tables and waits now */
static void build_fast(jit_t *j)
{
    dsp56k_t *d = j->d;
    for (int k = 0; k < 4; k++) {
        int space = k >> 1;
        for (unsigned p = 0; p < 256; p++) {
            uint32_t *h = (k & 1 ? d->wpage : d->rpage)[space][p];
            j->fast[k][p] = h && !d->dws[space][p] ? addr32(h) - (p << 10) : 0;
        }
    }
}

/* Everything goes: the pages too (the core's write pages a page of the code
 * memory took stay NULL: the slow way, until build_pages()) */
static void drop_all(jit_t *j)
{
    build_fast(j);
    memset(j->baked, 0, sizeof(j->baked));
    memset(j->page, 0, sizeof(j->page));
    memset(j->pblk, 0, sizeof(j->pblk));
    memset(j->hcode, 0, sizeof(j->hcode));
    j->npool = 0;
    j->top = (uint8_t *)(uintptr_t)j->leave + 64;       /* (the prologue and epilogue stay) */
    j->top = (uint8_t *)(((uintptr_t)j->top + 127) & ~(uintptr_t)127);
    j->flush = false;
    j->st.flushes++;
}

static void jit_flush(dsp56k_t *d)
{
    memset(d->jit->rewritten, 0, sizeof(d->jit->rewritten));   /* (another program, perhaps) */
    d->jit->flush = true;
    d->attn = true;                                     /* (a block that was running leaves) */
}

/* The core's data writes into a page of the code memory (its 256 words
 * from h) the slow way in every space that maps it: slow_write(). A block
 * that writes there at an address of its own has the page's host address
 * in its code: everything goes at the next look between blocks (the
 * translation under way too: jit_run()) */
static void jit_protect(dsp56k_t *d, const uint32_t *h)
{
    jit_t *j = d->jit;
    for (int s = 0; s < 3; s++) {
        for (unsigned p = 0; p < DSP56K_PAGES; p++) {
            const uint32_t *w = d->wpage[s][p];
            if (w && w < h + 256 && w + 256 > h) {
                d->wpage[s][p] = NULL;
                if (s != DSP56K_P) {
                    j->fast[2 * s + 1][p] = 0;
                    if (j->baked[s][p]) {
                        j->flush = true;
                    }
                }
            }
        }
    }
}

/* P: page p's blocks: taken from the pool when the fetch map has the
 * internal P: RAM or a page of the code memory there, else `dead` */
static __attribute__((noinline)) jit_page_t *jit_page(dsp56k_t *d, unsigned p)
{
    jit_t *j = d->jit;
    uint32_t *h = d->fpage[p];
    int hp = -1;                                        /* (its page of the code memory; 256: the P: RAM) */
    if (!h) {
    } else if (p < 2 && h == d->pram + 256 * p) {
        hp = 256;
    } else if (d->code_words && h >= d->code_mem && h + 256 <= d->code_mem + d->code_words &&
               !((h - d->code_mem) & 255)) {
        hp = (int)((h - d->code_mem) >> 8);
    }
    jit_page_t *pg = &j->dead;
    if (hp >= 0 && j->npool < JIT_POOL) {
        pg = &j->pool[j->npool++];
        memset(pg, 0, sizeof(*pg));
        pg->host = h;
        pg->p = (uint16_t)p;
        if (hp < 256) {
            pg->alias = j->hcode[hp];
            j->hcode[hp] = pg;
            jit_protect(d, h);
        }
        j->pblk[p] = addr32(pg->blk);
    }
    j->page[p] = pg;
    return pg;
}

/* The same, NULL for none */
static jit_page_t *jit_live(dsp56k_t *d, unsigned p)
{
    jit_page_t *pg = d->jit->page[p];
    if (!pg) {
        pg = jit_page(d, p);
    }
    return pg == &d->jit->dead ? NULL : pg;
}

static inline bool rewritten(const jit_t *j, uint16_t a)
{
    return (j->rewritten[a >> 3] >> (a & 7)) & 1;
}

/* The word at offset off of page pg was written (core: by the program
 * itself): the blocks made from it go */
static void jit_drop_word(dsp56k_t *d, jit_page_t *pg, unsigned off, bool core)
{
    jit_t *j = d->jit;
    if (!pg->covered[off]) {
        return;
    }
    pg->covered[off] = 0;
    int a = pg->p << 8 | (int)off;
    if (core && ++pg->patched[off] >= JIT_PATCHED && !rewritten(j, (uint16_t)a)) {
        j->rewritten[a >> 3] |= (uint8_t)(1u << (a & 7));      /* (code it patches: out of blocks) */
        j->st.rewritten++;
    }
    for (int s = a < 2 * JIT_INSNS ? 0 : a - 2 * JIT_INSNS; s <= a; s++) {
        jit_page_t *sp = j->page[s >> 8];
        if (!sp || sp == &j->dead) {
            continue;
        }
        jit_block_t *b = &sp->blk[s & 255];
        if (b->entry && a <= b->last + 1) {             /* (a one-word last: one word more than it has) */
            b->entry = 0;
            sp->heat[s & 255] = 0;
            j->st.drops++;
        }
    }
    d->attn = true;                                     /* (a block that was running leaves: its code may be this) */
}

/* A write into the internal P: RAM (the core's slow_write(): core, or
 * dsp56k_poke()): the blocks made from that word go */
static void jit_write_p(dsp56k_t *d, uint16_t a, uint32_t v, bool core)
{
    d->pram[a] = v & W24;
    jit_page_t *pg = d->jit->page[a >> 8];
    if (pg && pg->host == d->pram + (a & 0x100)) {
        jit_drop_word(d, pg, a & 255, core);
    }
}

static void jit_wrote(dsp56k_t *d, const uint32_t *host, uint32_t words, bool core);

void dsp56k_wrote_code(dsp56k_t *d, const uint32_t *host, uint32_t words)
{
    jit_wrote(d, host, words, false);
}

/* The program's own write into external memory (slow_write()) */
static void jit_core_wrote(dsp56k_t *d, const uint32_t *host)
{
    if (d->code_words && host >= d->code_mem && host < d->code_mem + d->code_words) {
        jit_wrote(d, host, 1, true);
    }
}

/* Words of the code memory written (core: by the program): the blocks made
 * from them go, at each P: address they were taken at */
static void jit_wrote(dsp56k_t *d, const uint32_t *host, uint32_t words, bool core)
{
    jit_t *j = d->jit;
    const uint32_t *w = host < d->code_mem ? d->code_mem : host, *hi = host + words;
    if (hi > d->code_mem + d->code_words) {
        hi = d->code_mem + d->code_words;
    }
    while (w < hi) {
        uint32_t i = (uint32_t)(w - d->code_mem);
        const uint32_t *pend = d->code_mem + ((i | 255) + 1);
        if (pend > hi) {
            pend = hi;
        }
        for (jit_page_t *pg = j->hcode[i >> 8]; pg; pg = pg->alias) {
            for (uint32_t k = i; k < i + (uint32_t)(pend - w); k++) {
                jit_drop_word(d, pg, k & 255, core);
            }
        }
        w = pend;
    }
}

static void translate(dsp56k_t *d, uint16_t start, unsigned max);

/* Words the short way until a block or the run's end (jit_run()'s, apart:
 * the dispatcher's own frame stays small) */
static __attribute__((noinline)) uint64_t jit_words(dsp56k_t *d, uint64_t clk, uint64_t stop)
{
    jit_t *j = d->jit;
    uint32_t *ops = d->ops, mask = d->ops_mask, n = 0;
    const jit_page_t *pg, *dead = &j->dead;
    do {
        clk = run_one(d, clk, ops, mask);
        n++;
    } while (!d->attn && clk < stop &&
             ((pg = j->page[d->pc >> 8]) == dead ||
              (pg && !pg->blk[d->pc & 255].entry && pg->heat[d->pc & 255] == 255)));
    d->insns += n;
    return clk;
}

/* run_fast() with blocks: a block where there is one for the PC, else the
 * short way's word, and the heat counted */
static void jit_run(dsp56k_t *d)
{
    jit_t *j = d->jit;
    uint64_t stop = d->until < next_event(d) ? d->until : next_event(d), clk = d->clk;
    if (j->flush) {
        drop_all(j);
    }
    do {
        uint16_t pc = d->pc;
        jit_page_t *pg = j->page[pc >> 8];
        if (!pg) {
            pg = jit_page(d, pc >> 8);
            if (j->flush) {
                drop_all(j);                            /* (a block wrote that page by its host address) */
                continue;
            }
        }
        {
            jit_block_t *b = &pg->blk[pc & 255];
            if (b->entry) {
                if (b->scale == d->scale &&
                    !((d->sr & DSP56K_LF) && (uint16_t)(d->la - pc) < (uint16_t)(b->last - pc))) {
                    uint64_t room = stop - clk;
                    j->budget = room > (1u << 30) ? (int32_t)(1u << 30) : (int32_t)room;
                    uint32_t i0 = d->insns;
                    d->insns -= b->k0;                  /* (its exits count from the block's first word) */
                    j->clk0 = clk;
                    int32_t left;
                    PS_TIME(DSP56K_PS_C_BLOCKS, left = enter(j, d, b->entry));
                    clk = j->clk0 + (uint32_t)(j->budget - left);  /* (jit_more() may have moved the start) */
                    d->clk = clk;
                    stop = d->until < next_event(d) ? d->until : next_event(d);
                    j->st.runs++;
                    j->st.insns += d->insns - i0;
                    j->st.chained += j->chains;
                    j->chains = 0;
                    if (j->flush) {
                        drop_all(j);
                    }
                    continue;
                }
                b->entry = 0;                           /* (another scaling mode, LA inside: made again) */
                pg->heat[pc & 255] = 0;
                j->st.drops++;
            } else if (pg->heat[pc & 255] < 255 && ++pg->heat[pc & 255] >= JIT_HOT) {
                translate(d, pc, JIT_INSNS);
                if (j->flush) {
                    drop_all(j);                        /* (a page it took was written by host address) */
                }
                continue;
            }
        }
        PS_TIME(DSP56K_PS_C_WORDS, clk = jit_words(d, clk, stop));
    } while (!d->attn && clk < stop);
}

/* A word the core's way from within a block (its first word at P:at, the
 * block's clocks left before it; the run's short way: run_one() less the
 * clock's update after it): its clocks. (The block's
 * callees aligned: a RISC-V jalr drops the target's bit 0, and the host's
 * functions may lie anywhere) */
static __attribute__((aligned(4))) uint32_t jit_one(dsp56k_t *d, uint32_t at, int32_t left)
{
    d->clk = d->jit->clk0 + (uint32_t)(d->jit->budget - left);  /* (the word's start: bus callbacks and the
                                                                   peripherals read it; blocks keep it in s1) */
    uint32_t w = fetch_first(d, (uint16_t)at);
    d->pc = (uint16_t)(at + 1);
    exec_word(d, &d->ops[op_index(d, (uint16_t)at)], w);
    d->jit->st.helped++;
    return d->cyc;
}

/* A block's clocks ran out at P:at (before the word there, or in a poll's
 * spin; `left` <= 0 the clocks left): if the run stops there only for the
 * SSI's frame (dsp56k_ssi_frames()), the frame is taken as dsp56k_run()
 * would between runs and the block goes on with the clocks to the next
 * stop (returned, > 0, the run's start moved there); else `left`, and the
 * block leaves. (The core's clock and PC as the run's; insns lags) */
static __attribute__((aligned(4))) int32_t jit_more(dsp56k_t *d, uint32_t at, int32_t left)
{
    jit_t *j = d->jit;
    uint64_t clk = j->clk0 + (uint32_t)(j->budget - left);
    if (clk < d->frame_next || clk >= d->until || clk >= d->next_timer) {
        return left;
    }
    d->clk = clk;
    d->pc = (uint16_t)at;
    PS_WHERE(DSP56K_PS_F_BLOCK);
    frames(d);
    uint64_t stop = d->until < next_event(d) ? d->until : next_event(d);
    if (d->attn || stop <= clk) {
        return left;
    }
    uint64_t room = stop - clk;
    j->clk0 = clk;
    j->budget = room > (1u << 30) ? (int32_t)(1u << 30) : (int32_t)room;
    j->st.frames++;
    return j->budget;
}

/* A block leaving after the word at P:at (len words; d->pc past it) for
 * attention: a DO loop's end as after() takes it */
static __attribute__((aligned(4))) void jit_after(dsp56k_t *d, uint32_t at, uint32_t len)
{
    if ((d->sr & DSP56K_LF) && (uint16_t)(d->la - at) < len) {
        loop_end(d);
    }
}

/* A DO loop's last pass at a block's end (loop_end() with LC 1: LF, LA
 * and LC from the stack) */
static __attribute__((aligned(4))) void jit_loop_out(dsp56k_t *d)
{
    loop_end(d);
}

/* An ALU operation by alu() (the ones without code of their own) */
static __attribute__((aligned(4))) void jit_alu(dsp56k_t *d, uint32_t op)
{
    alu(d, op);
}

/* ======================================================================
 * The translation
 * ====================================================================== */

typedef struct {
    dsp56k_t *d;
    jit_t *j;
    rv_t *R;
    uint8_t scale;
    int lexit;                              /* the shared exit (a1 the PC, a2 the words run) */
    int lfall;                              /* the word at hand: its way by jit_one() */
    bool slow;                              /* it can't have code of its own (reverse carry) */
    uint16_t m[8];                          /* M0-M7 as the code expects them (checked where used): the core's
                                               at the translation, then what the block's MOVECs set */
} jx_t;

/* A MOVEC between M0-M7 and a register (dsp56k.c's H_EXEC: the translator's
 * own form): X0-B, R0-R7, N0-N7, M0-M7 on the other side, nothing that
 * reaches SR, OMR, the stack, LA or LC */
#define HX_MOVEC_R  31

static inline bool movec_mreg(uint32_t w)
{
    unsigned e = (w >> 8) & 0x3F;
    return (w & 0xFF40E0) == 0x0440A0 && (w & 0x18) == 0 && e >= 0x04 && e < 0x28;
}

/* An exit here: the PC and the words run so far */
static void emit_exit(jx_t *x, uint16_t pc, unsigned k)
{
    rv_t *R = x->R;
    rv_li(R, A1, pc);
    rv_li(R, A2, k);
    rv_jl(R, x->lexit);
}

/* An exit after the word at P:at (len words), k words run: a DO loop's
 * end there taken first (jit_after()) */
static void emit_exit_after(jx_t *x, uint16_t at, int len, unsigned k)
{
    rv_t *R = x->R;
    rv_li(R, A1, (uint16_t)(at + len));
    rv_sh(R, A1, o_pc, S0);
    rv_mv(R, A0, S0);
    rv_li(R, A1, at);
    rv_li(R, A2, (uint32_t)len);
    rv_call(R, addr32((const void *)jit_after));
    rv_lhu(R, A1, o_pc, S0);
    rv_li(R, A2, k);
    rv_jl(R, x->lexit);
}

/* ---- Registers by their 5-bit codes ($04-$1F) ---- */

static int acc_off(int b)
{
    return b ? o_b : o_a;
}

static int xy_off(unsigned code)
{
    switch (code & 3) {
    case 0: return o_x0;
    case 1: return o_x1;
    case 2: return o_y0;
    default: return o_y1;
    }
}

/* dst = acc_read24(b): scaled, limited (L set) */
static void emit_acc24(jx_t *x, int b, int dst)
{
    rv_t *R = x->R;
    int off = acc_off(b), e = x->scale == 1 ? 24 : x->scale == 2 ? 22 : 23;
    int llim = rv_new_label(R), ldone = rv_new_label(R);
    rv_lw(R, T3, off + 4, S0);
    rv_srai(R, T4, T3, e);
    rv_addi(R, T4, T4, 1);
    rv_sltiu(R, T4, T4, 2);
    rv_beqz(R, T4, llim);
    switch (x->scale) {
    case 1:
        rv_slli(R, dst, T3, 7);
        rv_srli(R, dst, dst, 8);
        break;
    case 2:
        rv_lw(R, T4, off, S0);
        rv_srli(R, T4, T4, 31);
        rv_slli(R, dst, T3, 1);
        rv_or(R, dst, dst, T4);
        rv_slli(R, dst, dst, 8);
        rv_srli(R, dst, dst, 8);
        break;
    default:
        rv_slli(R, dst, T3, 8);
        rv_srli(R, dst, dst, 8);
        break;
    }
    rv_jl(R, ldone);
    rv_place(R, llim);
    rv_lhu(R, T4, o_sr, S0);
    rv_ori(R, T4, T4, DSP56K_L);
    rv_sh(R, T4, o_sr, S0);
    rv_li(R, dst, 0x7FFFFF);
    rv_slt(R, T4, T3, X0);                              /* (negative: $800000) */
    rv_add(R, dst, dst, T4);
    rv_place(R, ldone);
}

/* dst = reg_read(code), 24 bits (A and B limited: SR's L) */
static void emit_rd(jx_t *x, unsigned code, int dst)
{
    rv_t *R = x->R;
    switch (code) {
    case 0x04: case 0x05: case 0x06: case 0x07:
        rv_lw(R, dst, xy_off(code), S0);
        rv_slli(R, dst, dst, 8);
        rv_srli(R, dst, dst, 8);
        return;
    case 0x08: case 0x09:                               /* A0 B0 */
        rv_lw(R, dst, acc_off(code & 1), S0);
        rv_srli(R, dst, dst, 8);
        return;
    case 0x0A: case 0x0B:                               /* A2 B2: sign-extended */
        rv_lw(R, dst, acc_off(code & 1) + 4, S0);
        rv_srai(R, dst, dst, 24);
        rv_slli(R, dst, dst, 8);
        rv_srli(R, dst, dst, 8);
        return;
    case 0x0C: case 0x0D:                               /* A1 B1 */
        rv_lw(R, dst, acc_off(code & 1) + 4, S0);
        rv_slli(R, dst, dst, 8);
        rv_srli(R, dst, dst, 8);
        return;
    case 0x0E: case 0x0F:
        emit_acc24(x, code & 1, dst);
        return;
    default:
        rv_lhu(R, dst, (code & 8 ? o_n : o_r) + 2 * (int)(code & 7), S0);
        return;
    }
}

/* reg_write(code, src) (src's bits above 23 ignored) */
static void emit_wr(jx_t *x, unsigned code, int src)
{
    rv_t *R = x->R;
    int off;
    switch (code) {
    case 0x04: case 0x05: case 0x06: case 0x07:
        rv_slli(R, T3, src, 8);
        rv_srai(R, T3, T3, 8);
        rv_sw(R, T3, xy_off(code), S0);
        return;
    case 0x08: case 0x09:                               /* A0: bits 31-8 of the low word */
        off = acc_off(code & 1);
        rv_lw(R, T3, off, S0);
        rv_andi(R, T3, T3, 0xFF);
        rv_slli(R, T4, src, 8);
        rv_or(R, T3, T3, T4);
        rv_sw(R, T3, off, S0);
        return;
    case 0x0A: case 0x0B:                               /* A2: the high word's top byte */
        off = acc_off(code & 1) + 4;
        rv_lw(R, T3, off, S0);
        rv_slli(R, T3, T3, 8);
        rv_srli(R, T3, T3, 8);
        rv_slli(R, T4, src, 24);
        rv_or(R, T3, T3, T4);
        rv_sw(R, T3, off, S0);
        return;
    case 0x0C: case 0x0D:                               /* A1: the high word's low 24 bits */
        off = acc_off(code & 1) + 4;
        rv_lw(R, T3, off, S0);
        rv_srli(R, T3, T3, 24);
        rv_slli(R, T3, T3, 24);
        rv_slli(R, T4, src, 8);
        rv_srli(R, T4, T4, 8);
        rv_or(R, T3, T3, T4);
        rv_sw(R, T3, off, S0);
        return;
    case 0x0E: case 0x0F:                               /* A: align24(sx24) */
        off = acc_off(code & 1);
        rv_slli(R, T3, src, 8);
        rv_srai(R, T3, T3, 8);
        rv_sw(R, T3, off + 4, S0);
        rv_sw(R, X0, off, S0);
        return;
    default:
        rv_sh(R, src, (code & 8 ? o_n : o_r) + 2 * (int)(code & 7), S0);
        return;
    }
}

/* ---- The AGU ---- */

/* rd = v (a constant) */
static void emit_and_const(jx_t *x, int rd, int rs, uint32_t v)
{
    rv_t *R = x->R;
    if (v < 2048) {
        rv_andi(R, rd, rs, (int32_t)v);
    } else {
        rv_li(R, T1, v);
        rv_and(R, rd, rs, T1);
    }
}

static void emit_add_const(jx_t *x, int rd, int rs, int32_t v)
{
    rv_t *R = x->R;
    if (imm12(v)) {
        rv_addi(R, rd, rs, v);
    } else {
        rv_li(R, T1, (uint32_t)v);
        rv_add(R, rd, rs, T1);
    }
}

/* out = agu_update(Rn = r, v, minus): v 1 or (use_n) Nn; r and out 16 bits
 * clean, neither of T0-T2, A3-A5. Mn as the block expects it (x->m),
 * checked (another: to lfall); reverse carry: no code of its own (x->slow) */
static void emit_agu(jx_t *x, int rn, bool use_n, bool minus, int r, int out)
{
    rv_t *R = x->R;
    uint16_t m = x->m[rn];
    int ldone = rv_new_label(R);
    if (m == 0) {
        x->slow = true;
        return;
    }
    rv_lhu(R, A3, o_m + 2 * rn, S0);                    /* Mn: as the translation saw it? */
    if (m == 0xFFFF) {
        rv_xori(R, T0, A3, -1);
        rv_slli(R, T0, T0, 16);
        rv_bnez(R, T0, x->lfall);
    } else {
        rv_li(R, T0, m);
        rv_bcc(R, RV_BNE, A3, T0, x->lfall);
    }
    if (use_n) {
        rv_lhu(R, A4, o_n + 2 * rn, S0);
    }
    if (m == 0xFFFF) {                                  /* linear */
        if (use_n) {
            if (minus) {
                rv_sub(R, out, r, A4);
            } else {
                rv_add(R, out, r, A4);
            }
        } else {
            rv_addi(R, out, r, minus ? -1 : 1);
        }
    } else {
        uint32_t mask = m;                              /* 2^k - 1 >= Mn */
        mask |= mask >> 1; mask |= mask >> 2; mask |= mask >> 4; mask |= mask >> 8;
        int32_t M = (int32_t)m + 1;
        if (!use_n) {
            if (minus) {                                /* wraps when Rn's low bits are 0 */
                emit_and_const(x, T0, r, mask);
                rv_addi(R, out, r, -1);
                rv_bnez(R, T0, ldone);
                emit_add_const(x, out, out, M);
            } else {                                    /* wraps when they pass Mn */
                emit_and_const(x, T0, r, mask);
                rv_addi(R, T0, T0, 1);
                rv_addi(R, out, r, 1);
                rv_li(R, T2, m);
                rv_bcc(R, RV_BGEU, T2, T0, ldone);
                emit_add_const(x, out, out, -M);
            }
        } else {
            int lnotdec = rv_new_label(R);
            rv_li(R, A5, mask);
            rv_and(R, T0, r, A5);                       /* low: Rn's k bits and v's */
            if (minus) {
                rv_xori(R, T1, A4, -1);
                rv_and(R, T1, T1, A5);
                rv_addi(R, T1, T1, 1);
                rv_add(R, T0, T0, T1);
                rv_sub(R, out, r, A4);
            } else {
                rv_and(R, T1, A4, A5);
                rv_add(R, T0, T0, T1);
                rv_add(R, out, r, A4);
            }
            rv_slli(R, T1, A4, 16);                     /* (Nn's sign in bit 31) */
            if (minus) {
                rv_bcc(R, RV_BLT, T1, X0, lnotdec);     /* (a decrement: Nn >= 0) */
            } else {
                rv_bcc(R, RV_BGE, T1, X0, lnotdec);     /* (a decrement: Nn < 0) */
            }
            rv_li(R, T2, mask + 1);                     /* a decrement wraps when low < 2^k */
            rv_bcc(R, RV_BGEU, T0, T2, ldone);
            emit_add_const(x, out, out, M);
            rv_jl(R, ldone);
            rv_place(R, lnotdec);                       /* an increment when low > Mn */
            rv_bcc(R, RV_BGEU, A3, T0, ldone);
            emit_add_const(x, out, out, -M);
        }
    }
    rv_place(R, ldone);
    rv_slli(R, out, out, 16);
    rv_srli(R, out, out, 16);
}

/* An effective address MMMRRR (not 110) without side effects: the address
 * into addr, Rn's new value into nr (*store: it changes); extra clocks
 * into *cyc (MMM 101, 111). addr, nr: not T0-T4, A3-A5 */
static void emit_ea(jx_t *x, unsigned mmmrrr, int addr, int nr, bool *store, unsigned *cyc)
{
    rv_t *R = x->R;
    unsigned mmm = (mmmrrr >> 3) & 7, rn = mmmrrr & 7;
    rv_lhu(R, addr, o_r + 2 * (int)rn, S0);
    *store = mmm <= 3 || mmm == 7;
    switch (mmm) {
    case 0: emit_agu(x, (int)rn, true, true, addr, nr); break;
    case 1: emit_agu(x, (int)rn, true, false, addr, nr); break;
    case 2: emit_agu(x, (int)rn, false, true, addr, nr); break;
    case 3: emit_agu(x, (int)rn, false, false, addr, nr); break;
    case 5: emit_agu(x, (int)rn, true, false, addr, addr); *cyc += 2; break;
    case 7: emit_agu(x, (int)rn, false, true, addr, nr); rv_mv(R, addr, nr); *cyc += 2; break;
    default: break;                                     /* (Rn) */
    }
}

/* ---- Memory ---- */

/* The fast way's check of an access to space at the address in addr: the
 * page mapped with no wait states (pa: and off port A); the word's host
 * address into ptr (not T0-T2) */
static void emit_page(jx_t *x, int space, bool write, bool pa, int addr, int ptr)
{
    rv_t *R = x->R;
    rv_srli(R, T0, addr, 8);
    rv_slli(R, T1, T0, 2);
    rv_add(R, T1, T1, S3);
    rv_lw(R, ptr, (space * 2 + (write ? 1 : 0)) * 1024 - 2048, T1);
    rv_beqz(R, ptr, x->lfall);
    if (pa) {
        rv_add(R, T1, T0, S4);
        rv_lbu(R, T2, space * 256, T1);
        rv_bnez(R, T2, x->lfall);
    }
    rv_slli(R, T1, addr, 2);
    rv_add(R, ptr, ptr, T1);
}

/* L:'s two: X: and Y: at the same address, both off port A */
static void emit_page2(jx_t *x, bool write, int addr, int px, int py)
{
    rv_t *R = x->R;
    rv_srli(R, T0, addr, 8);
    rv_slli(R, T1, T0, 2);
    rv_add(R, T1, T1, S3);
    rv_lw(R, px, (write ? 1 : 0) * 1024 - 2048, T1);
    rv_beqz(R, px, x->lfall);
    rv_lw(R, py, (write ? 3 : 2) * 1024 - 2048, T1);
    rv_beqz(R, py, x->lfall);
    rv_add(R, T1, T0, S4);
    rv_lbu(R, T2, 0, T1);
    rv_bnez(R, T2, x->lfall);
    rv_lbu(R, T2, 256, T1);
    rv_bnez(R, T2, x->lfall);
    rv_slli(R, T1, addr, 2);
    rv_add(R, px, px, T1);
    rv_add(R, py, py, T1);
}

/* An X: or Y: access at an address known now: its host address on a mapped
 * page, its wait states added to *cyc (as page_waits(): the OMR's, BCR's
 * and map's now, which the block's life keeps); NULL: the slow way (the
 * bus, the peripherals, the data ROMs' writes, a page of the code memory:
 * jit_protect()). A write's page is noted (`baked`): if a page of the code
 * memory takes it later, the blocks go */
static uint32_t *static_mem(jx_t *x, int space, bool write, uint16_t a, unsigned *cyc)
{
    dsp56k_t *d = x->d;
    uint32_t *p = (write ? d->wpage : d->rpage)[space][a >> 8];
    if (!p) {
        return NULL;
    }
    unsigned w = d->dws[space][a >> 8];
    *cyc += w == 0xFF ? (internal_page(d, space, a) ? 0 : ext_waits(d, space, a)) : w;
    if (write) {
        x->j->baked[space][a >> 8] = 1;
    }
    return p + (a & 255);
}

/* ======================================================================
 * The data ALU
 * ====================================================================== */

/* f = E U N Z of the 64-bit result rh:rl (SR's bits) */
static void emit_eunz(jx_t *x, int rh, int rl, int f)
{
    rv_t *R = x->R;
    rv_srli(R, T0, rh, 21);
    rv_add(R, T0, T0, S2);
    rv_lbu(R, f, 0, T0);
    rv_or(R, T1, rh, rl);
    rv_sltiu(R, T1, T1, 1);
    rv_slli(R, T1, T1, 2);
    rv_or(R, f, f, T1);
}

/* SR's bits in mask become f's */
static void emit_ccr(jx_t *x, unsigned mask, int f)
{
    rv_t *R = x->R;
    rv_lhu(R, T0, o_sr, S0);
    rv_andi(R, T0, T0, ~(int32_t)mask);
    rv_or(R, T0, T0, f);
    rv_sh(R, T0, o_sr, S0);
}

/* f |= V (and L) from v (0 or 1) */
static void emit_or_v(jx_t *x, int f, int v)
{
    rv_t *R = x->R;
    rv_slli(R, T1, v, 1);
    rv_or(R, f, f, T1);
    rv_slli(R, T1, v, 6);
    rv_or(R, f, f, T1);
}

/* rh:rl = dh:dl + sh:sl (or minus); c: the carry (borrow) out of 64 bits,
 * v: the overflow (each 0 or 1). Registers all apart */
static void emit_addsub(jx_t *x, bool minus, int dh, int dl, int sh, int sl, int rh, int rl, int c, int v)
{
    rv_t *R = x->R;
    if (!minus) {
        rv_add(R, rl, dl, sl);
        rv_sltu(R, T2, rl, dl);                         /* (the low word's carry) */
        rv_add(R, rh, dh, sh);
        rv_add(R, rh, rh, T2);
        if (c >= 0) {                                   /* r < d as 64 bits */
            rv_sltu(R, c, rh, dh);
            rv_xor(R, T1, rh, dh);
            rv_sltiu(R, T1, T1, 1);
            rv_and(R, T1, T1, T2);
            rv_or(R, c, c, T1);
        }
        if (v >= 0) {                                   /* ~(d ^ s) & (d ^ r) < 0 */
            rv_xor(R, v, dh, sh);
            rv_xori(R, v, v, -1);
            rv_xor(R, T1, dh, rh);
            rv_and(R, v, v, T1);
            rv_srli(R, v, v, 31);
        }
    } else {
        rv_sltu(R, T2, dl, sl);                         /* (the low word's borrow) */
        rv_sub(R, rl, dl, sl);
        if (c >= 0) {                                   /* d < s as 64 bits */
            rv_sltu(R, c, dh, sh);
            rv_xor(R, T1, dh, sh);
            rv_sltiu(R, T1, T1, 1);
            rv_and(R, T1, T1, T2);
            rv_or(R, c, c, T1);
        }
        rv_sub(R, rh, dh, sh);
        rv_sub(R, rh, rh, T2);
        if (v >= 0) {                                   /* (d ^ s) & (d ^ r) < 0 */
            rv_xor(R, v, dh, sh);
            rv_xor(R, T1, dh, rh);
            rv_and(R, v, v, T1);
            rv_srli(R, v, v, 31);
        }
    }
}

/* round56() at the scaling mode's position: rh:rl in place; vr its
 * overflow (0 or 1). T0-T2 used */
static void emit_round(jx_t *x, int rh, int rl, int vr)
{
    rv_t *R = x->R;
    int lskip = rv_new_label(R);
    rv_mv(R, T2, rh);                                   /* (the high word before) */
    switch (x->scale) {
    case 1:                                             /* one = bit 32: low = bits 32-0 */
        rv_addi(R, rh, rh, 1);
        rv_andi(R, T0, rh, 1);
        rv_or(R, T0, T0, rl);
        rv_bnez(R, T0, lskip);
        rv_andi(R, rh, rh, -3);                         /* (exactly half: bit 33 cleared) */
        rv_place(R, lskip);
        rv_andi(R, rh, rh, -2);
        rv_li(R, rl, 0);
        break;
    case 2:                                             /* one = bit 30: low = bits 30-0 */
        rv_lui(R, T0, 0x40000);
        rv_add(R, T1, rl, T0);
        rv_sltu(R, T0, T1, rl);
        rv_add(R, rh, rh, T0);
        rv_mv(R, rl, T1);
        rv_slli(R, T0, rl, 1);
        rv_bnez(R, T0, lskip);
        rv_li(R, rl, 0);                                /* (exactly half: bit 31 cleared) */
        rv_place(R, lskip);
        rv_srli(R, rl, rl, 31);
        rv_slli(R, rl, rl, 31);
        break;
    default:                                            /* one = bit 31: low = the low word */
        rv_lui(R, T0, 0x80000);
        rv_add(R, T1, rl, T0);
        rv_sltu(R, T0, T1, rl);
        rv_add(R, rh, rh, T0);
        rv_bnez(R, T1, lskip);
        rv_andi(R, rh, rh, -2);                         /* (exactly half: bit 32 cleared) */
        rv_place(R, lskip);
        rv_li(R, rl, 0);
        break;
    }
    /* V: a positive one added: the sign went from + to - (~old & new) */
    if (vr >= 0) {
        rv_xori(R, vr, T2, -1);
        rv_and(R, vr, vr, rh);
        rv_srli(R, vr, vr, 31);
    }
}

/* Loads of an ALU source: sh:sl = alu_src(jjj, db) */
static void emit_src(jx_t *x, unsigned jjj, int db, int sh, int sl)
{
    rv_t *R = x->R;
    switch (jjj) {
    case 0: case 1:
        rv_lw(R, sl, acc_off(!db), S0);
        rv_lw(R, sh, acc_off(!db) + 4, S0);
        return;
    case 2: case 3:                                     /* X1:X0, Y1:Y0 */
        rv_lw(R, sh, jjj == 2 ? o_x1 : o_y1, S0);
        rv_lw(R, sl, jjj == 2 ? o_x0 : o_y0, S0);
        rv_slli(R, sl, sl, 8);
        return;
    default:                                            /* X0 Y0 X1 Y1 at bits 47-24 */
        rv_lw(R, sh, jjj == 4 ? o_x0 : jjj == 5 ? o_y0 : jjj == 6 ? o_x1 : o_y1, S0);
        rv_li(R, sl, 0);
        return;
    }
}

/* The logical operations' flags (logic_flags()) for D1 in d1 (24 bits) and
 * C (c: a register, or -1: unchanged) */
static void emit_logic_ccr(jx_t *x, int d1, int c)
{
    rv_t *R = x->R;
    rv_srli(R, A6, d1, 20);                             /* N from bit 23 */
    rv_andi(R, A6, A6, DSP56K_N);
    rv_sltiu(R, T1, d1, 1);
    rv_slli(R, T1, T1, 2);
    rv_or(R, A6, A6, T1);
    if (c >= 0) {
        rv_or(R, A6, A6, c);
    }
    emit_ccr(x, DSP56K_N | DSP56K_Z | DSP56K_V | (c >= 0 ? DSP56K_C : 0), A6);
}

/* D1 (24 bits) into the accumulator: with_acc1() (d1 clean) */
static void emit_set_acc1(jx_t *x, int db, int dh, int d1)
{
    rv_t *R = x->R;
    rv_srli(R, dh, dh, 24);
    rv_slli(R, dh, dh, 24);
    rv_or(R, dh, dh, d1);
    rv_sw(R, dh, acc_off(db) + 4, S0);
}

/* One ALU operation by code of its own; false: none (alu()'s) */
static bool emit_alu(jx_t *x, unsigned op)
{
    rv_t *R = x->R;
    int db = (op >> 3) & 1, off = acc_off(db);
    /* registers: A0:A1 D, A2:A7 S, S11? no: T3:T4 S? -- d: A0 (high) A1 (low),
       s: A2 (high) A7 (low), r: T3 (high) T4 (low), c: T5, v: A6 (flags too) */
    if (op & 0x80) {                                    /* MPY(R) MAC(R) */
        static const uint8_t q1[8] = { 4, 6, 5, 7, 4, 6, 5, 7 }, q2[8] = { 4, 6, 4, 6, 7, 4, 6, 5 };
        unsigned q = (op >> 4) & 7;
        int o1 = xy_off(q1[q]), o2 = xy_off(q2[q]);
        rv_lw(R, A2, o1, S0);
        rv_lw(R, A7, o2, S0);
        rv_mul(R, T4, A2, A7);                          /* the 48-bit product, then << 9 */
        rv_mulh(R, T3, A2, A7);
        rv_slli(R, T3, T3, 9);
        rv_srli(R, T0, T4, 23);
        rv_or(R, T3, T3, T0);
        rv_slli(R, T4, T4, 9);
        if (op & 4) {                                   /* - */
            rv_sltu(R, T0, X0, T4);
            rv_sub(R, T3, X0, T3);
            rv_sub(R, T3, T3, T0);
            rv_sub(R, T4, X0, T4);
        }
        bool mac = (op & 2) != 0;
        if (mac) {
            rv_lw(R, A1, off, S0);
            rv_lw(R, A0, off + 4, S0);
            rv_mv(R, A2, T3);
            rv_mv(R, A7, T4);
            emit_addsub(x, false, A0, A1, A2, A7, T3, T4, -1, A6);
        }
        if (op & 1) {
            emit_round(x, T3, T4, mac ? T5 : -1);
            if (mac) {
                rv_or(R, A6, A6, T5);
            }
        }
        rv_andi(R, T4, T4, -256);
        rv_sw(R, T4, off, S0);
        rv_sw(R, T3, off + 4, S0);
        emit_eunz(x, T3, T4, A5);
        if (mac) {
            emit_or_v(x, A5, A6);
        }
        emit_ccr(x, DSP56K_E | DSP56K_U | DSP56K_N | DSP56K_Z | DSP56K_V, A5);
        return true;
    }
    unsigned jjj = (op >> 4) & 7, kkk = op & 7;
    if (jjj <= 1) {
        switch ((jjj << 3) | kkk) {
        case 0x00:                                      /* MOVE */
            return true;
        case 0x01:                                      /* TFR */
            emit_src(x, 0, db, A2, A7);
            rv_sw(R, A7, off, S0);
            rv_sw(R, A2, off + 4, S0);
            return true;
        case 0x03:                                      /* TST: E U N Z, V cleared */
            rv_lw(R, A1, off, S0);
            rv_lw(R, A0, off + 4, S0);
            emit_eunz(x, A0, A1, A5);
            emit_ccr(x, DSP56K_E | DSP56K_U | DSP56K_N | DSP56K_Z | DSP56K_V, A5);
            return true;
        case 0x05:                                      /* CMP */
        case 0x08:                                      /* ADD */
        case 0x0C: {                                    /* SUB */
            bool minus = kkk != 0;
            rv_lw(R, A1, off, S0);
            rv_lw(R, A0, off + 4, S0);
            emit_src(x, 0, db, A2, A7);
            emit_addsub(x, minus, A0, A1, A2, A7, T3, T4, T5, A6);
            if (kkk != 5) {
                rv_sw(R, T4, off, S0);
                rv_sw(R, T3, off + 4, S0);
            }
            emit_eunz(x, T3, T4, A5);
            emit_or_v(x, A5, A6);
            rv_or(R, A5, A5, T5);
            emit_ccr(x, 0x3F, A5);
            return true;
        }
        case 0x0B:                                      /* CLR */
            rv_sw(R, X0, off, S0);
            rv_sw(R, X0, off + 4, S0);
            rv_li(R, A5, DSP56K_U | DSP56K_Z);
            emit_ccr(x, DSP56K_E | DSP56K_U | DSP56K_N | DSP56K_Z | DSP56K_V, A5);
            return true;
        default:
            return false;
        }
    }
    if (jjj <= 3) {                                     /* X, Y; the shifts */
        switch (kkk) {
        case 0:                                         /* ADD X,D */
        case 4: {                                       /* SUB X,D */
            rv_lw(R, A1, off, S0);
            rv_lw(R, A0, off + 4, S0);
            emit_src(x, jjj, db, A2, A7);
            emit_addsub(x, kkk == 4, A0, A1, A2, A7, T3, T4, T5, A6);
            rv_sw(R, T4, off, S0);
            rv_sw(R, T3, off + 4, S0);
            emit_eunz(x, T3, T4, A5);
            emit_or_v(x, A5, A6);
            rv_or(R, A5, A5, T5);
            emit_ccr(x, 0x3F, A5);
            return true;
        }
        case 2:
            rv_lw(R, A1, off, S0);
            rv_lw(R, A0, off + 4, S0);
            if (jjj == 2) {                             /* ASR: C from bit 8, V cleared */
                rv_srli(R, T5, A1, 8);
                rv_andi(R, T5, T5, 1);
                rv_srli(R, T4, A1, 1);
                rv_slli(R, T0, A0, 31);
                rv_or(R, T4, T4, T0);
                rv_andi(R, T4, T4, -256);
                rv_srai(R, T3, A0, 1);
                rv_sw(R, T4, off, S0);
                rv_sw(R, T3, off + 4, S0);
                emit_eunz(x, T3, T4, A5);
                rv_or(R, A5, A5, T5);
            } else {                                    /* ASL: C from bit 63, V if bits 63 62 differ */
                rv_srli(R, T5, A0, 31);
                rv_slli(R, T3, A0, 1);
                rv_srli(R, T0, A1, 31);
                rv_or(R, T3, T3, T0);
                rv_slli(R, T4, A1, 1);
                rv_xor(R, A6, A0, T3);
                rv_srli(R, A6, A6, 31);
                rv_sw(R, T4, off, S0);
                rv_sw(R, T3, off + 4, S0);
                emit_eunz(x, T3, T4, A5);
                emit_or_v(x, A5, A6);
                rv_or(R, A5, A5, T5);
            }
            emit_ccr(x, 0x3F, A5);
            return true;
        case 3:                                         /* LSR LSL on D1 */
            rv_lw(R, A0, off + 4, S0);
            rv_slli(R, A1, A0, 8);
            rv_srli(R, A1, A1, 8);                      /* d1 */
            if (jjj == 2) {
                rv_andi(R, T5, A1, 1);
                rv_srli(R, A1, A1, 1);
            } else {
                rv_srli(R, T5, A1, 23);
                rv_slli(R, A1, A1, 9);
                rv_srli(R, A1, A1, 8);
            }
            emit_set_acc1(x, db, A0, A1);
            emit_logic_ccr(x, A1, T5);
            return true;
        default:
            return false;
        }
    }
    /* X0 Y0 X1 Y1 */
    int ro = jjj == 4 ? o_x0 : jjj == 5 ? o_y0 : jjj == 6 ? o_x1 : o_y1;
    switch (kkk) {
    case 0:                                             /* ADD */
    case 4:                                             /* SUB */
    case 5: {                                           /* CMP */
        rv_lw(R, A1, off, S0);
        rv_lw(R, A0, off + 4, S0);
        rv_lw(R, A2, ro, S0);
        rv_li(R, A7, 0);
        emit_addsub(x, kkk != 0, A0, A1, A2, A7, T3, T4, T5, A6);
        if (kkk != 5) {
            rv_sw(R, T4, off, S0);
            rv_sw(R, T3, off + 4, S0);
        }
        emit_eunz(x, T3, T4, A5);
        emit_or_v(x, A5, A6);
        rv_or(R, A5, A5, T5);
        emit_ccr(x, 0x3F, A5);
        return true;
    }
    case 1:                                             /* TFR */
        rv_lw(R, A2, ro, S0);
        rv_sw(R, A2, off + 4, S0);
        rv_sw(R, X0, off, S0);
        return true;
    case 2: case 3: case 6:                             /* OR EOR AND on D1 */
        rv_lw(R, A0, off + 4, S0);
        rv_slli(R, A1, A0, 8);
        rv_srli(R, A1, A1, 8);
        rv_lw(R, A2, ro, S0);
        rv_slli(R, A2, A2, 8);
        rv_srli(R, A2, A2, 8);
        if (kkk == 2) {
            rv_or(R, A1, A1, A2);
        } else if (kkk == 3) {
            rv_xor(R, A1, A1, A2);
        } else {
            rv_and(R, A1, A1, A2);
        }
        emit_set_acc1(x, db, A0, A1);
        emit_logic_ccr(x, A1, -1);
        return true;
    default:
        return false;
    }
}

/* An ALU operation: its own code, or alu() (op 0: none) */
static void emit_alu_any(jx_t *x, unsigned op)
{
    if (!op || emit_alu(x, op)) {
        return;
    }
    rv_t *R = x->R;
    rv_mv(R, A0, S0);
    rv_li(R, A1, op);
    rv_call(R, addr32((const void *)jit_alu));
}

/* ======================================================================
 * The words
 * ====================================================================== */

/* XY moves' registers (X0 X1 A B, Y0 Y1 A B) and modes (MM -> MMM) */
static const uint8_t xy_mmm[4] = { 4, 1, 2, 3 };

/* An effective address field's (6 bits) mode: register indirect without
 * an extension word (0-5, 7); 6: absolute or immediate */
static inline bool ea_indirect(unsigned ea)
{
    return (ea >> 3) != 6;
}

/* The word at P:at by code of its own (w, ext: its words; h: decode()'s
 * form): false if not this way (the caller has it helped). The fast way's
 * checks go to x->lfall; *cyc: its clocks */
static bool emit_native(jx_t *x, uint16_t at, uint32_t w, uint32_t ext, unsigned h, unsigned *cyc)
{
    rv_t *R = x->R;
    dsp56k_t *d = x->d;
    unsigned op = w & 0xFF;
    *cyc = 2 + d->fws[at >> 8];
    switch (h) {
    case H_NOP:
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        return true;
    case H_NONE:
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        emit_alu_any(x, op);
        return true;
    case H_IMM: {
        unsigned code = (w >> 16) & 0x1F;
        uint32_t i = (w >> 8) & 0xFF;
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        emit_alu_any(x, op);
        rv_li(R, S7, fraction_reg(code) ? i << 16 : i);
        emit_wr(x, code, S7);
        return true;
    }
    case H_REG:
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        emit_rd(x, (w >> 13) & 0x1F, S7);
        emit_alu_any(x, op);
        emit_wr(x, (w >> 8) & 0x1F, S7);
        return true;
    case H_UPD: {
        unsigned mmmrrr = ((w >> 11) & 3) << 3 | ((w >> 8) & 7);
        bool st;
        emit_ea(x, mmmrrr, S9, S10, &st, cyc);
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        if (st) {
            rv_sh(R, S10, o_r + 2 * (int)(mmmrrr & 7), S0);
        }
        emit_alu_any(x, op);
        return true;
    }
    case H_EA: case H_EAR_LD: case H_EAR_ST: case H_EAA_LD: case H_EAA_ST: case H_EAS_LD: case H_EAS_ST: {
        unsigned ea = (w >> 8) & 0x3F, code = ((w >> 17) & 0x18) | ((w >> 16) & 7);
        int space = (w >> 19) & 1 ? DSP56K_Y : DSP56K_X;
        bool ld = (w >> 15) & 1, eaf = (w & 0x4000) != 0, st = false, imm = false, tx = false;
        unsigned rn = ea & 7;
        if (eaf && !ea_indirect(ea)) {                  /* absolute or immediate: the extension word */
            *cyc += 2 + d->fws[(uint16_t)(at + 1) >> 8];
            imm = (ea & 4) != 0;
            if (!imm) {
                uint32_t *p = static_mem(x, space, !ld, (uint16_t)ext, cyc);
                tx = !p && !ld && space == DSP56K_X && (uint16_t)ext == 0xFFEF;     /* (the SSI's TX: as periph_write()) */
                if (!p && !tx) {
                    return false;
                }
                if (p) {
                    rv_li(R, S9, addr32(p));
                }
            }
        } else if (!eaf) {                              /* aa */
            uint32_t *p = static_mem(x, space, !ld, (uint16_t)ea, cyc);
            if (!p) {
                return false;
            }
            rv_li(R, S9, addr32(p));
        } else {
            emit_ea(x, ea, A1, S10, &st, cyc);
            emit_page(x, space, !ld, false, A1, S9);
        }
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        bool pre = eaf && (ea >> 3) == 7;
        if (!ld && !pre) {
            emit_rd(x, code, S7);                       /* (before Rn's update) */
        }
        if (st) {
            rv_sh(R, S10, o_r + 2 * (int)rn, S0);
        }
        if (ld) {
            if (imm) {
                rv_li(R, S7, ext & W24);
            } else {
                rv_lw(R, S7, 0, S9);
            }
        } else if (pre) {
            emit_rd(x, code, S7);
        }
        emit_alu_any(x, op);
        if (ld) {
            emit_wr(x, code, S7);
        } else if (tx) {                                /* TX, TDE and TUE cleared (no attention: none made due) */
            rv_slli(R, T0, S7, 8);
            rv_srli(R, T0, T0, 8);
            rv_sw(R, T0, (int32_t)offsetof(dsp56k_t, ssi.tx), S0);
            rv_lbu(R, T0, (int32_t)offsetof(dsp56k_t, ssi.sr), S0);
            rv_andi(R, T0, T0, ~(int32_t)(SSISR_TDE | SSISR_TUE) & 0xFF);
            rv_sb(R, T0, (int32_t)offsetof(dsp56k_t, ssi.sr), S0);
        } else {
            rv_slli(R, T0, S7, 8);
            rv_srli(R, T0, T0, 8);
            rv_sw(R, T0, 0, S9);
        }
        return true;
    }
    case H_XY: {
        unsigned xrn = (w >> 8) & 7, yrn = ((w >> 13) & 3) | (xrn < 4 ? 4 : 0);
        unsigned xs = (w >> 18) & 3, ys = (w >> 16) & 3;
        unsigned xreg = xs < 2 ? 0x04 + xs : 0x0C + xs, yreg = ys < 2 ? 0x06 + ys : 0x0C + ys;
        bool xw = (w >> 15) & 1, yw = (w >> 22) & 1, xst, yst;
        unsigned xmmm = xy_mmm[(w >> 11) & 3], ymmm = xy_mmm[(w >> 20) & 3];
        emit_ea(x, xmmm << 3 | xrn, A1, S7, &xst, cyc);
        emit_page(x, DSP56K_X, !xw, true, A1, S9);
        emit_ea(x, ymmm << 3 | yrn, A2, S8, &yst, cyc);
        emit_page(x, DSP56K_Y, !yw, true, A2, S10);
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        if (xst) {
            rv_sh(R, S7, o_r + 2 * (int)xrn, S0);
        }
        if (yst) {
            rv_sh(R, S8, o_r + 2 * (int)yrn, S0);
        }
        if (xw) {
            rv_lw(R, S7, 0, S9);
        } else {
            emit_rd(x, xreg, S7);
        }
        if (yw) {
            rv_lw(R, S8, 0, S10);
        } else {
            emit_rd(x, yreg, S8);
        }
        emit_alu_any(x, op);
        if (xw) {
            emit_wr(x, xreg, S7);
        } else {
            rv_slli(R, T0, S7, 8);
            rv_srli(R, T0, T0, 8);
            rv_sw(R, T0, 0, S9);
        }
        if (yw) {
            emit_wr(x, yreg, S8);
        } else {
            rv_slli(R, T0, S8, 8);
            rv_srli(R, T0, T0, 8);
            rv_sw(R, T0, 0, S10);
        }
        return true;
    }
    case H_L: {
        unsigned ea = (w >> 8) & 0x3F, lll = ((w >> 17) & 4) | ((w >> 16) & 3);
        bool ld = (w >> 15) & 1, st = false;
        if (lll >= 4) {
            return false;                               /* (A, B, AB, BA: limited 48 bits: the core's) */
        }
        if (!(w & 0x4000) || !ea_indirect(ea)) {        /* aa, absolute: both halves known now */
            uint16_t a = (uint16_t)ea;
            if (w & 0x4000) {
                a = (uint16_t)ext;
                *cyc += 2 + d->fws[(uint16_t)(at + 1) >> 8];
            }
            if (on_port_a(d, DSP56K_X, a) && on_port_a(d, DSP56K_Y, a)) {
                *cyc += 2;                              /* (both external: as H_L) */
            }
            uint32_t *px = static_mem(x, DSP56K_X, !ld, a, cyc);
            uint32_t *py = static_mem(x, DSP56K_Y, !ld, a, cyc);
            if (!px || !py) {
                return false;
            }
            rv_li(R, S9, addr32(px));
            rv_li(R, S10, addr32(py));
        } else {
            emit_ea(x, ea, A1, S8, &st, cyc);
            emit_page2(x, !ld, A1, S9, S10);
        }
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        if (st) {
            rv_sh(R, S8, o_r + 2 * (int)(ea & 7), S0);
        }
        int lo_off = lll == 0 ? o_a : lll == 1 ? o_b : 0;
        if (ld) {
            rv_lw(R, S7, 0, S9);
            rv_lw(R, S8, 0, S10);
        } else if (lll <= 1) {                          /* A10 B10: A1, A0 */
            rv_lw(R, S7, lo_off + 4, S0);
            rv_slli(R, S7, S7, 8);
            rv_srli(R, S7, S7, 8);
            rv_lw(R, S8, lo_off, S0);
            rv_srli(R, S8, S8, 8);
        } else {                                        /* X1:X0, Y1:Y0 */
            emit_rd(x, lll == 2 ? 0x05 : 0x07, S7);
            emit_rd(x, lll == 2 ? 0x04 : 0x06, S8);
        }
        emit_alu_any(x, op);
        if (ld) {
            if (lll <= 1) {                             /* l_write(): A1:A0 into bits 55-8, A2 kept */
                rv_lw(R, T3, lo_off + 4, S0);
                rv_srli(R, T3, T3, 24);
                rv_slli(R, T3, T3, 24);
                rv_slli(R, T4, S7, 8);
                rv_srli(R, T4, T4, 8);
                rv_or(R, T3, T3, T4);
                rv_sw(R, T3, lo_off + 4, S0);
                rv_lw(R, T3, lo_off, S0);
                rv_andi(R, T3, T3, 0xFF);
                rv_slli(R, T4, S8, 8);
                rv_or(R, T3, T3, T4);
                rv_sw(R, T3, lo_off, S0);
            } else {
                emit_wr(x, lll == 2 ? 0x05 : 0x07, S7);
                emit_wr(x, lll == 2 ? 0x04 : 0x06, S8);
            }
        } else {
            rv_slli(R, T0, S7, 8);
            rv_srli(R, T0, T0, 8);
            rv_sw(R, T0, 0, S9);
            rv_slli(R, T0, S8, 8);
            rv_srli(R, T0, T0, 8);
            rv_sw(R, T0, 0, S10);
        }
        return true;
    }
    case H_XR: {
        unsigned ea = (w >> 8) & 0x3F;
        bool ld = (w >> 15) & 1, st = false, imm = false;
        unsigned reg, dreg;
        int space, sacc;
        if (!(w & 0x4000)) {                            /* X:R: ff X0 X1 A B, S2 A/B -> Y0/Y1 */
            unsigned f = (w >> 18) & 3;
            reg = f < 2 ? 0x04 + f : 0x0C + f;
            dreg = (w & 0x10000) ? 0x07 : 0x06;
            sacc = (w >> 17) & 1;
            space = DSP56K_X;
        } else {                                        /* R:Y: S1 A/B -> X0/X1, ff Y0 Y1 A B */
            unsigned f = (w >> 16) & 3;
            reg = f < 2 ? 0x06 + f : 0x0C + f;
            dreg = (w & 0x40000) ? 0x05 : 0x04;
            sacc = (w >> 19) & 1;
            space = DSP56K_Y;
        }
        if (!ea_indirect(ea)) {
            *cyc += 2 + d->fws[(uint16_t)(at + 1) >> 8];
            imm = (ea & 4) != 0;
            if (!imm) {
                uint32_t *p = static_mem(x, space, !ld, (uint16_t)ext, cyc);
                if (!p) {
                    return false;
                }
                rv_li(R, S9, addr32(p));
            }
        } else {
            emit_ea(x, ea, A1, S10, &st, cyc);
            emit_page(x, space, !ld, false, A1, S9);
        }
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        emit_acc24(x, sacc, S8);                        /* (first: as H_XR) */
        if (st) {
            rv_sh(R, S10, o_r + 2 * (int)(ea & 7), S0);
        }
        if (ld) {
            if (imm) {
                rv_li(R, S7, ext & W24);
            } else {
                rv_lw(R, S7, 0, S9);
            }
        } else {
            emit_rd(x, reg, S7);
        }
        emit_alu_any(x, op);
        if (ld) {
            emit_wr(x, reg, S7);
        } else {
            rv_slli(R, T0, S7, 8);
            rv_srli(R, T0, T0, 8);
            rv_sw(R, T0, 0, S9);
        }
        emit_wr(x, dreg, S8);
        return true;
    }
    case H_MOVEC_M: {                                   /* (as the short way's: #xx, aa, absolute, #xxxx, (Rn)...) */
        unsigned mi = w & 7, f6 = (w >> 8) & 0x3F;
        int moff = o_m + 2 * (int)mi;
        bool ld = (w >> 15) & 1, st = false;
        int space = (w >> 6) & 1 ? DSP56K_Y : DSP56K_X;
        if ((w & 0x80) || ((w & 0x4000) && f6 == 0x34)) {     /* #xx, #xxxx */
            uint32_t v = (w & 0x80) ? (w >> 8) & 0xFF : ext & 0xFFFF;
            if (!(w & 0x80)) {
                *cyc += 2 + d->fws[(uint16_t)(at + 1) >> 8];
            }
            rv_addi(R, S1, S1, -(int32_t)*cyc);
            rv_li(R, S7, v);
            rv_sh(R, S7, moff, S0);
            return true;
        }
        if (!(w & 0x4000) || f6 == 0x30) {             /* aa, absolute */
            uint16_t a = (uint16_t)f6;
            if (w & 0x4000) {
                a = (uint16_t)ext;
                *cyc += 2 + d->fws[(uint16_t)(at + 1) >> 8];
            }
            uint32_t *p = static_mem(x, space, !ld, a, cyc);
            if (!p) {
                return false;
            }
            rv_li(R, S9, addr32(p));
        } else {                                        /* (Rn)-Nn (Rn)+Nn (Rn)- (Rn)+ (Rn): Mn's old value */
            emit_ea(x, f6, A1, S10, &st, cyc);
            emit_page(x, space, !ld, false, A1, S9);
        }
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        if (st) {
            rv_sh(R, S10, o_r + 2 * (int)(f6 & 7), S0);
        }
        if (ld) {
            rv_lw(R, S7, 0, S9);
            rv_sh(R, S7, moff, S0);                     /* (its low 16 bits) */
        } else {
            rv_lhu(R, S7, moff, S0);
            rv_sw(R, S7, 0, S9);
        }
        return true;
    }
    case HX_MOVEC_R: {                                  /* (as execute(): reg_read(), then reg_write()) */
        unsigned e = (w >> 8) & 0x3F, mi = w & 7;
        rv_addi(R, S1, S1, -(int32_t)*cyc);
        if (w & 0x8000) {                               /* Mn = e */
            if (e >= 0x20) {
                rv_lhu(R, S7, o_m + 2 * (int)(e & 7), S0);
            } else {
                emit_rd(x, e, S7);
            }
            rv_sh(R, S7, o_m + 2 * (int)mi, S0);
        } else {                                        /* e = Mn */
            rv_lhu(R, S7, o_m + 2 * (int)mi, S0);
            if (e >= 0x20) {
                rv_sh(R, S7, o_m + 2 * (int)(e & 7), S0);
            } else {
                emit_wr(x, e, S7);
            }
        }
        return true;
    }
    default:
        return false;
    }
}

/* What a word just translated leaves in M0-M7 (x->m: the block's
 * expectations; a value from memory or another register: as it was) */
static void track_m(jx_t *x, uint32_t w, unsigned h, uint32_t ext)
{
    unsigned mi = w & 7, e = (w >> 8) & 0x3F;
    if (h == H_MOVEC_M && (w & 0x80)) {
        x->m[mi] = (uint16_t)((w >> 8) & 0xFF);
    } else if (h == H_MOVEC_M && (w & 0x4000) && e == 0x34) {
        x->m[mi] = (uint16_t)ext;
    } else if (h == HX_MOVEC_R && e >= 0x20) {
        if (w & 0x8000) {
            x->m[mi] = x->m[e & 7];
        } else {
            x->m[e & 7] = x->m[mi];
        }
    }
}

/* A poll of a status register that only reads it (`JCLR/JSET #n,X:pp,*`: SSISR,
 * HSR, SSR; periph_read() changes nothing for them): its field's offset in
 * dsp56k_t, or -1 */
static int poll_field(uint32_t w, unsigned h, uint16_t at, uint32_t ext)
{
    if (h != H_JBIT || ((w >> 14) & 3) != 2 || (w & 0x40) || (uint16_t)ext != at) {
        return -1;                                      /* (X:pp, to itself) */
    }
    switch (0xFFC0 + ((w >> 8) & 0x3F)) {
    case 0xFFEE: return (int)offsetof(dsp56k_t, ssi.sr);
    case 0xFFE9: return (int)offsetof(dsp56k_t, hi.hsr);
    case 0xFFF1: return (int)offsetof(dsp56k_t, sci.ssr);
    default: return -1;
    }
}

/* Can a block hold this word (by either way)? Not if it may jump, or if it
 * reaches SR, OMR, SP, the stack, LA, LC (MOVEP with a register) */
static bool straight(uint32_t w, unsigned h)
{
    if (h == HX_MOVEC_R) {
        return true;
    }
    if (!((H_STRAIGHT >> h) & 1)) {
        return false;
    }
    if (h == H_MOVEP || h == H_MOVEP_PR) {
        unsigned kind = (w >> 6) & 3, f6 = (w >> 8) & 0x3F;
        if ((h == H_MOVEP_PR || kind == 0) && f6 >= 0x39) {
            return false;
        }
    }
    return true;
}

/* A plain JMP (to an address, not JSR, not Jcc; not JMP *): its target */
static bool jmp_target(uint32_t w, unsigned h, uint16_t at, uint32_t ext, uint16_t *target)
{
    if (h == H_JXXX && ((w >> 16) & 0xF) == 0xC && !(w & 0xF000)) {
        *target = (uint16_t)(w & 0xFFF);                /* JMP xxx */
    } else if (h == H_JEA && ((w >> 8) & 0x3F) == 0x30 && !(w & 0x20) && !(w & 0x10000)) {
        *target = (uint16_t)ext;                        /* JMP >xxxx */
    } else {
        return false;
    }
    return *target != at;
}

/* Code off the straight way (a check's failure, the clocks run out),
 * gathered and placed in islands between words, a jump over each:
 * conditional branches reach 4 KB, a block's code ~20 KB */
enum { COLD_MORE, COLD_HELP };
typedef struct {
    int label, back;                        /* its own; where the block goes on */
    uint16_t at, len;
    uint8_t k, kind;
} cold_t;

#define JIT_ISLAND  1024                    /* straight code (bytes) before the gathered stubs follow */

static void emit_cold(jx_t *x, const cold_t *c)
{
    rv_t *R = x->R;
    int lout = rv_new_label(R);
    rv_place(R, c->label);
    rv_mv(R, A0, S0);
    rv_li(R, A1, c->at);
    rv_mv(R, A2, S1);
    if (c->kind == COLD_MORE) {                 /* the clocks ran out before the word at `at` */
        rv_call(R, addr32((const void *)jit_more));
        rv_blez(R, A0, lout);
        rv_mv(R, S1, A0);                       /* (a frame taken: on) */
        rv_jl(R, c->back);
        rv_place(R, lout);
        emit_exit(x, c->at, c->k);
    } else {                                    /* the word the core's way (its fast way's checks failed) */
        rv_call(R, addr32((const void *)jit_one));
        rv_sub(R, S1, S1, A0);
        rv_lbu(R, T0, o_attn, S0);
        rv_bnez(R, T0, lout);
        rv_jl(R, c->back);
        rv_place(R, lout);
        emit_exit_after(x, c->at, c->len, c->k + 1u);  /* (attention: the run's next look) */
    }
}

static void flush_cold(jx_t *x, cold_t *cold, unsigned *n, uint32_t **island)
{
    rv_t *R = x->R;
    if (*n) {
        int lcont = rv_new_label(R);
        rv_jl(R, lcont);
        for (unsigned i = 0; i < *n; i++) {
            emit_cold(x, &cold[i]);
        }
        rv_place(R, lcont);
        *n = 0;
    }
    *island = R->p;
}

/* The checks and the jump of a chain: T0 the target's jit_block_t, `pc`
 * its address (a register, or a constant when pc < 0: t); to lout unless
 * the dispatcher would enter that block now (made, this scaling mode, no
 * LA inside it but its last word while LF is set) */
static void emit_chain_go(jx_t *x, int pc, uint16_t t, unsigned k, int lout)
{
    rv_t *R = x->R;
    int lok = rv_new_label(R);
    rv_lw(R, T1, (int32_t)offsetof(jit_block_t, entry), T0);
    rv_beqz(R, T1, lout);
    rv_lbu(R, T2, (int32_t)offsetof(jit_block_t, scale), T0);
    rv_li(R, T3, x->scale);
    rv_bcc(R, RV_BNE, T2, T3, lout);
    rv_lhu(R, T2, o_sr, S0);
    rv_slli(R, T2, T2, 16);                     /* (LF: SR's bit 15) */
    rv_bgez(R, T2, lok);
    rv_lhu(R, T2, o_la, S0);                    /* (LA - t) against (its last word - t), 16 bits */
    rv_lhu(R, T3, (int32_t)offsetof(jit_block_t, last), T0);
    if (pc < 0 && imm12(-(int32_t)t)) {
        rv_addi(R, T2, T2, -(int32_t)t);
        rv_addi(R, T3, T3, -(int32_t)t);
    } else if (pc < 0) {
        rv_li(R, T4, t);                        /* (an address past an addi's 12 bits) */
        rv_sub(R, T2, T2, T4);
        rv_sub(R, T3, T3, T4);
    } else {
        rv_sub(R, T2, T2, pc);
        rv_sub(R, T3, T3, pc);
    }
    rv_slli(R, T2, T2, 16);
    rv_slli(R, T3, T3, 16);
    rv_bcc(R, RV_BLTU, T2, T3, lout);
    rv_place(R, lok);
    rv_lbu(R, T2, (int32_t)offsetof(jit_block_t, k0), T0);
    rv_lw(R, T3, o_insns, S0);
    rv_addi(R, T3, T3, (int32_t)k);
    rv_sub(R, T3, T3, T2);                      /* (its exits count from its first word) */
    rv_sw(R, T3, o_insns, S0);
    uint32_t c = addr32(&x->j->chains);
    int32_t lo = (int32_t)(c << 20) >> 20;
    rv_lui(R, T0, (c - (uint32_t)lo) >> 12);
    rv_lw(R, T2, lo, T0);
    rv_addi(R, T2, T2, 1);
    rv_sw(R, T2, lo, T0);
    rv_jalr(R, X0, T1, 0);
}

/* The block goes on at P:t, k words run (the run's clocks left, and the
 * dispatcher would enter the block there), else leaves for t */
static void emit_chain(jx_t *x, uint16_t t, unsigned k)
{
    rv_t *R = x->R;
    int lout = rv_new_label(R);
    jit_page_t *tp = jit_live(x->d, t >> 8);          /* (its page taken now: its blocks have a place) */
    if (tp) {
        uint32_t a = addr32(&tp->blk[t & 255]);
        int32_t lo = (int32_t)(a << 20) >> 20;
        rv_blez(R, S1, lout);
        rv_lui(R, T0, (a - (uint32_t)lo) >> 12);
        rv_addi(R, T0, T0, lo);
        emit_chain_go(x, -1, t, k, lout);
    }
    rv_place(R, lout);
    emit_exit(x, t, k);
}

/* The same to the address in A3 */
static void emit_chain_a3(jx_t *x, unsigned k)
{
    rv_t *R = x->R;
    int lout = rv_new_label(R);
    uint32_t a = addr32(x->j->pblk);
    int32_t lo = (int32_t)(a << 20) >> 20;
    rv_blez(R, S1, lout);
    rv_srli(R, T2, A3, 8);                      /* (its page's blocks, pblk[]; none: out) */
    rv_slli(R, T2, T2, 2);
    rv_lui(R, T0, (a - (uint32_t)lo) >> 12);
    rv_add(R, T0, T0, T2);
    rv_lw(R, T0, lo, T0);
    rv_beqz(R, T0, lout);
    rv_andi(R, T2, A3, 255);
    rv_slli(R, T2, T2, 3);                      /* (x 8: sizeof(jit_block_t)) */
    rv_add(R, T0, T0, T2);
    emit_chain_go(x, A3, 0, k, lout);
    rv_place(R, lout);
    rv_mv(R, A1, A3);
    rv_li(R, A2, k);
    rv_jl(R, x->lexit);
}

/* A block's end after its last word (P:last, len words; k words run): with
 * LF set and LA in that word, the DO loop's end (loop_end(), as after()
 * takes it): LC counted down and on at the loop's start (SSH), its last
 * pass's restore by jit_loop_out(); then, or else, on at `at` */
static void emit_end(jx_t *x, uint16_t at, uint16_t last, int len, unsigned k)
{
    rv_t *R = x->R;
    int lnorm = rv_new_label(R), lone = rv_new_label(R);
    rv_lhu(R, T2, o_sr, S0);
    rv_slli(R, T2, T2, 16);
    rv_bgez(R, T2, lnorm);                      /* (LF clear) */
    rv_lhu(R, T2, o_la, S0);
    if (imm12(-(int32_t)last)) {
        rv_addi(R, T2, T2, -(int32_t)last);
    } else {
        rv_li(R, T3, last);                     /* (an address past an addi's 12 bits) */
        rv_sub(R, T2, T2, T3);
    }
    rv_slli(R, T2, T2, 16);
    rv_srli(R, T2, T2, 16);
    rv_li(R, T3, (uint32_t)len);
    rv_bcc(R, RV_BGEU, T2, T3, lnorm);          /* (LA not in that word) */
    rv_lhu(R, T2, o_lc, S0);
    rv_addi(R, T3, T2, -1);
    rv_beqz(R, T3, lone);
    rv_sh(R, T3, o_lc, S0);                     /* (LC 0: 65536 passes) */
    rv_lbu(R, T4, o_sp, S0);
    rv_andi(R, T4, T4, 15);
    rv_slli(R, T4, T4, 1);
    rv_add(R, T4, T4, S0);
    rv_lhu(R, A3, o_ssh, T4);
    emit_chain_a3(x, k);
    rv_place(R, lone);
    rv_mv(R, A0, S0);
    rv_call(R, addr32((const void *)jit_loop_out));
    rv_place(R, lnorm);
    emit_chain(x, at, k);
}

static void translate(dsp56k_t *d, uint16_t start, unsigned max)
{
    jit_t *j = d->jit;
    if ((uint32_t)(j->end - j->top) < JIT_ROOM) {
        drop_all(j);                                    /* (between blocks: nothing runs the old code) */
    }
    jit_page_t *spg = jit_live(d, start >> 8);
    if (!spg) {
        return;
    }
    jx_t xs = { .d = d, .j = j, .R = &j->rv, .scale = d->scale }, *x = &xs;
    memcpy(x->m, d->m, sizeof(x->m));
    rv_t *R = x->R;
    R->start = R->p = (uint32_t *)(void *)j->top;
    R->end = (uint32_t *)(void *)j->end;
    R->full = false;
    R->nlabels = R->nfixups = 0;
    x->lexit = rv_new_label(R);
    uint32_t entry = addr32(R->p);
    uint16_t at = start, last = start;
    unsigned k = 0, ncold = 0;
    bool lf = (d->sr & DSP56K_LF) != 0, jumped = false;
    uint16_t target = 0;                                /* (a JMP's) */
    static uint32_t ent[JIT_INSNS];                     /* each word's code (k > 0: entered there) */
    static uint16_t ent_at[JIT_INSNS];
    static cold_t cold[2 * JIT_INSNS];
    uint32_t *island = R->p;
    while (k < max) {
        jit_page_t *pg = jit_live(d, at >> 8);          /* (each word's page taken: a write there finds it) */
        if (!pg) {
            break;
        }
        uint32_t w = pg->host[at & 255] & W24;
        unsigned h = decode(w) >> 24;
        if (h == H_EXEC && movec_mreg(w)) {
            h = HX_MOVEC_R;
        }
        int len = dsp56k_insn_words(w);
        bool fits = at + len <= 0xFFFF;                 /* (no block wraps round) */
        uint32_t ext = 0;
        if (fits && len > 1) {
            jit_page_t *p2 = jit_live(d, (at + 1u) >> 8);
            fits = p2 != NULL;
            ext = fits ? p2->host[(at + 1u) & 255] & W24 : 0;
        }
        if (rewritten(j, at) || (len > 1 && rewritten(j, (uint16_t)(at + 1)))) {
            break;                                      /* (code the program patches: the core's, from memory) */
        }
        int poll = fits ? poll_field(w, h, at, ext) : -1;
        bool jmp = fits && jmp_target(w, h, at, ext, &target);
        if (poll < 0 && !jmp && (!straight(w, h) || !fits)) {
            break;
        }
        if ((uint32_t)((uint8_t *)R->p - (uint8_t *)island) > JIT_ISLAND) {
            flush_cold(x, cold, &ncold, &island);
        }
        if (k > 0) {                                    /* the run's end: leave before this word (or a frame) */
            int lmore = rv_new_label(R), lword = rv_new_label(R);
            rv_blez(R, S1, lmore);
            rv_place(R, lword);
            cold[ncold++] = (cold_t){ .label = lmore, .back = lword, .at = at, .k = (uint8_t)k,
                                      .kind = COLD_MORE };
        }
        ent[k] = addr32(R->p);
        ent_at[k] = at;
        if (poll >= 0) {                                /* a poll: on if it won't spin (as H_JBIT) */
            int32_t pc = (int32_t)(6 + d->fws[at >> 8] + d->fws[(uint16_t)(at + 1) >> 8]);
            int lpoll = rv_new_label(R), lgo = rv_new_label(R), lspin = rv_new_label(R), lout = rv_new_label(R);
            rv_place(R, lpoll);
            rv_addi(R, S1, S1, -pc);
            rv_lbu(R, T0, poll, S0);
            rv_srli(R, T0, T0, (int)(w & 0x1F));
            rv_andi(R, T0, T0, 1);
            if (w & 0x20) {                             /* JSET: spins while set */
                rv_beqz(R, T0, lgo);
            } else {
                rv_bnez(R, T0, lgo);
            }
            /* it spins: after()'s whole turns to the run's end at once (nothing
               can interrupt a block: no attention), then a frame and the next
               turn, or out at the poll; a turn jumps (to itself: in external
               memory with the pipeline's refill, jump()) */
            int32_t refill = d->ws[2] && !((d->omr & 3) != 3 && at < 0x200) ? 2 * (int32_t)d->ws[2] : 0;
            if (refill) {
                rv_addi(R, S1, S1, -refill);
            }
            rv_blez(R, S1, lspin);
            rv_addi(R, T0, S1, pc + refill - 1);
            rv_li(R, T1, (uint32_t)(pc + refill));
            rv_divu(R, T0, T0, T1);                     /* (the turns) */
            rv_mul(R, T1, T0, T1);
            rv_sub(R, S1, S1, T1);
            rv_lw(R, T1, o_insns, S0);
            rv_add(R, T1, T1, T0);
            rv_sw(R, T1, o_insns, S0);
            rv_place(R, lspin);
            rv_mv(R, A0, S0);
            rv_li(R, A1, at);
            rv_mv(R, A2, S1);
            rv_call(R, addr32((const void *)jit_more));
            rv_blez(R, A0, lout);
            rv_mv(R, S1, A0);
            rv_lw(R, T1, o_insns, S0);                  /* (the next turn) */
            rv_addi(R, T1, T1, 1);
            rv_sw(R, T1, o_insns, S0);
            rv_jl(R, lpoll);
            rv_place(R, lout);
            emit_exit(x, at, k + 1);
            rv_place(R, lgo);
        } else if (jmp) {                               /* JMP: the block's last word */
            int32_t c = 4 + (int32_t)d->fws[at >> 8];
            if (len > 1) {
                c += 2 + (int32_t)d->fws[(uint16_t)(at + 1) >> 8];
            }
            if (d->ws[2] && !((d->omr & 3) != 3 && target < 0x200)) {
                c += 2 * (int32_t)d->ws[2];             /* (the pipeline's refill: jump()) */
            }
            rv_addi(R, S1, S1, -c);
            jumped = true;
        } else {
            x->lfall = rv_new_label(R);
            int lnext = rv_new_label(R);
            unsigned cyc;
            uint32_t *mark = R->p;
            int nl = R->nlabels, nf = R->nfixups;
            x->slow = false;
            bool native = emit_native(x, at, w, ext, h, &cyc) && !x->slow;
            if (native) {
                bool checks = false;                    /* (its fast way's checks: the core's way apart) */
                for (int i = nf; i < R->nfixups; i++) {
                    checks |= R->fixup[i].label == x->lfall;
                }
                if (checks) {
                    cold[ncold++] = (cold_t){ .label = x->lfall, .back = lnext, .at = at, .len = (uint16_t)len,
                                              .k = (uint8_t)k, .kind = COLD_HELP };
                }
            } else {                                    /* (what it wrote goes: the word is helped) */
                R->p = mark;
                R->nlabels = nl;
                R->nfixups = nf;
                lnext = rv_new_label(R);
                int lout = rv_new_label(R);
                rv_mv(R, A0, S0);
                rv_li(R, A1, at);
                rv_mv(R, A2, S1);
                rv_call(R, addr32((const void *)jit_one));
                rv_sub(R, S1, S1, A0);
                rv_lbu(R, T0, o_attn, S0);
                rv_beqz(R, T0, lnext);
                rv_place(R, lout);
                emit_exit_after(x, at, len, k + 1);     /* (attention: the run's next look) */
            }
            rv_place(R, lnext);
            track_m(x, w, h, ext);
        }
        last = at;
        at = (uint16_t)(at + len);
        k++;
        if (jumped || (lf && (uint16_t)(d->la - last) < (uint16_t)len)) {
            break;                                      /* (a jump; the loop's last word) */
        }
    }
    if (k == 0 || R->full) {
        spg->heat[start & 255] = 255;                   /* (no block here) */
        return;
    }
    if (jumped && target != at) {
        emit_chain(x, target, k);                       /* (on to the next block, if there's one) */
    } else {
        emit_end(x, at, last, (int)(at - last), k);     /* (a DO loop's end, or on to the next block) */
    }
    flush_cold(x, cold, &ncold, &island);
    /* the shared exit: the PC, the words run, the clocks left */
    rv_place(R, x->lexit);
    rv_sh(R, A1, o_pc, S0);
    rv_lw(R, T0, o_insns, S0);
    rv_add(R, T0, T0, A2);
    rv_sw(R, T0, o_insns, S0);
    rv_mv(R, A0, S1);
    {
        int32_t lo = (int32_t)(j->leave << 20) >> 20;
        rv_lui(R, T6, (j->leave - (uint32_t)lo) >> 12);
        rv_jalr(R, X0, T6, lo);
    }
    if (R->full || !rv_link(R)) {
        spg->heat[start & 255] = 255;
        return;
    }
    size_t bytes = (size_t)((uint8_t *)R->p - j->top);
#ifdef DSP56K_JIT_DUMP
    {
        char name[256];
        snprintf(name, sizeof(name), "%s.%04X", DSP56K_JIT_DUMP, start);
        FILE *f = fopen(name, "wb");
        if (f) {
            fwrite(j->top, 1, bytes, f);
            fclose(f);
        }
    }
#endif
    sync_code(j->top, bytes);
    j->top = (uint8_t *)(((uintptr_t)R->p + 15) & ~(uintptr_t)15);
    spg->blk[start & 255] = (jit_block_t){ .entry = entry, .last = last, .scale = x->scale };
    for (unsigned i = 1; i < k; i++) {                  /* (its words as entries, where none is) */
        jit_block_t *b = &j->page[ent_at[i] >> 8]->blk[ent_at[i] & 255];
        if (ent[i] && !b->entry) {
            *b = (jit_block_t){ .entry = ent[i], .last = last, .scale = x->scale, .k0 = (uint8_t)i };
        }
    }
    for (uint16_t a = start; a != at; a++) {            /* (its words' pages were taken above) */
        j->page[a >> 8]->covered[a & 255] = 1;
    }
    j->st.translations++;
    j->st.blocks++;
}

/* ======================================================================
 * Set up
 * ====================================================================== */

/* (Tests: the word at the PC as a block of its own, run; its clocks, or -1:
 * none can be made) */
int dsp56k_jit_step(dsp56k_t *d)
{
    jit_t *j = d->jit;
    if (!j) {
        return -1;
    }
    drop_all(j);
    uint16_t pc = d->pc;
    translate(d, pc, 1);
    jit_page_t *pg = j->page[pc >> 8];
    jit_block_t *b = pg ? &pg->blk[pc & 255] : NULL;
    if (!b || !b->entry) {
        return -1;
    }
    uint64_t start = d->clk;
    uint32_t i0 = d->insns;
    j->budget = 1 << 30;
    j->clk0 = start;
    int32_t left = enter(j, d, b->entry);
    d->clk = j->clk0 + (uint32_t)(j->budget - left);
    j->st.runs++;                                       /* (counted as jit_run() counts) */
    j->st.insns += d->insns - i0;
    j->st.chained += j->chains;
    j->chains = 0;
    return (int)(d->clk - start);
}

uint32_t dsp56k_jit_state_bytes(void)
{
    return (uint32_t)sizeof(jit_t);
}

void dsp56k_jit_stats(const dsp56k_t *d, dsp56k_jit_stats_t *st)
{
    if (d->jit) {
        *st = d->jit->st;
    } else {
        memset(st, 0, sizeof(*st));
    }
}

bool dsp56k_jit_init(dsp56k_t *d, void *state, void *code, uint32_t code_bytes)
{
    o_a = (int32_t)offsetof(dsp56k_t, a);
    o_b = (int32_t)offsetof(dsp56k_t, b);
    o_x0 = (int32_t)offsetof(dsp56k_t, x0);
    o_x1 = (int32_t)offsetof(dsp56k_t, x1);
    o_y0 = (int32_t)offsetof(dsp56k_t, y0);
    o_y1 = (int32_t)offsetof(dsp56k_t, y1);
    o_r = (int32_t)offsetof(dsp56k_t, r);
    o_n = (int32_t)offsetof(dsp56k_t, n);
    o_m = (int32_t)offsetof(dsp56k_t, m);
    o_pc = (int32_t)offsetof(dsp56k_t, pc);
    o_sr = (int32_t)offsetof(dsp56k_t, sr);
    o_insns = (int32_t)offsetof(dsp56k_t, insns);
    o_attn = (int32_t)offsetof(dsp56k_t, attn);
    o_la = (int32_t)offsetof(dsp56k_t, la);
    o_lc = (int32_t)offsetof(dsp56k_t, lc);
    o_sp = (int32_t)offsetof(dsp56k_t, sp);
    o_ssh = (int32_t)offsetof(dsp56k_t, ssh);
    if (!imm12(o_insns) || !imm12(o_attn) || !imm12(o_sr) || !imm12(o_m + 16) || sizeof(d->attn) != 1 ||
        !imm12(o_la) || !imm12(o_lc) || !imm12(o_sp) || !imm12(o_ssh + 32) || sizeof(d->la) != 2 ||
        sizeof(d->lc) != 2 || sizeof(d->sp) != 1 || sizeof(d->ssh[0]) != 2 || sizeof(jit_block_t) != 8 ||
        !imm12((int32_t)offsetof(dsp56k_t, scale)) || sizeof(d->scale) != 1 ||
        sizeof(d->sr) != 2 || sizeof(d->r[0]) != 2 || code_bytes < JIT_ROOM + 4096 || !state || !code) {
        return false;
    }
    jit_t *j = state;
    memset(j, 0, sizeof(*j));
    memset(j->dead.heat, 255, sizeof(j->dead.heat));   /* (no block is ever made there) */
    j->d = d;
    j->code = code;
    j->end = j->code + code_bytes;
#ifndef ESP_PLATFORM
    rvsim_arena(code, code_bytes);
#endif
    /* E U N by bits 31-21 of a result's high word, per scaling mode (flags_eunz()) */
    for (int sc = 0; sc < 3; sc++) {
        int e = 23 + (sc & 1) - (sc >> 1);
        for (uint32_t i = 0; i < 2048; i++) {
            uint32_t hi = i << 21;
            int32_t t = (int32_t)hi >> e;
            uint8_t f = (uint32_t)(t + 1) > 1u ? DSP56K_E : 0;
            if (!(((hi >> e) ^ (hi >> (e - 1))) & 1)) {
                f |= DSP56K_U;
            }
            if ((int32_t)hi < 0) {
                f |= DSP56K_N;
            }
            j->eun[sc][i] = f;
        }
    }
    rv_t *R = &j->rv;
    R->start = R->p = (uint32_t *)code;
    R->end = (uint32_t *)(void *)j->end;
    R->full = false;
    R->nlabels = R->nfixups = 0;
    /* enter (a0 the core, a1 the block): ra, s0-s11 kept; s1 the budget, the
       page tables' bases */
    j->enter = addr32(R->p);
    rv_addi(R, SP, SP, -64);
    rv_sw(R, RA, 60, SP);
    for (int k = 0; k < 12; k++) {
        rv_sw(R, k < 2 ? S0 + k : S2 + k - 2, 56 - 4 * k, SP);
    }
    rv_mv(R, S0, A0);
    rv_li(R, T0, addr32(&j->budget));
    rv_lw(R, S1, 0, T0);
    rv_li(R, S3, addr32(j->fast) + 2048);
    rv_lbu(R, T0, (int32_t)offsetof(dsp56k_t, scale), S0);     /* (blocks run in their own scaling mode) */
    rv_slli(R, T0, T0, 11);
    rv_li(R, S2, addr32(j->eun));
    rv_add(R, S2, S2, T0);
    rv_li(R, T0, (uint32_t)offsetof(dsp56k_t, pa));
    rv_add(R, S4, S0, T0);
    rv_jalr(R, X0, A1, 0);
    /* leave (a0 the clocks left) */
    j->leave = addr32(R->p);
    rv_lw(R, RA, 60, SP);
    for (int k = 0; k < 12; k++) {
        rv_lw(R, k < 2 ? S0 + k : S2 + k - 2, 56 - 4 * k, SP);
    }
    rv_addi(R, SP, SP, 64);
    rv_ret(R);
    if (R->full) {
        return false;
    }
    sync_code(code, (size_t)((uint8_t *)R->p - (uint8_t *)code));
    d->jit = j;
    drop_all(j);
    j->st.flushes = 0;
    /* writes into the internal P: RAM the slow way from now on (they drop blocks) */
    if ((d->map_omr & 3) != 3) {
        d->wpage[DSP56K_P][0] = d->wpage[DSP56K_P][1] = NULL;
    }
    return true;
}
#endif
