/*
 * Motorola DSP56001 core (the DSP56000 family's 24-bit DSP), for the SGI
 * IRIS Indigo R3000's audio processor (../esp32sgi: IRIX's audio runs on
 * the IP12's DSP56001) and the Atari Falcon030 (its DSP56001 at 32 MHz:
 * ../esp32ste's falcon_dsp.c, in sdltt, since 2026-12-17). The design, with every fact's source in Motorola's manuals, is
 * docs/dsp56001-sketch-2026-12-07.md ("the sketch" below, its section
 * numbers in brackets).
 *
 * Instruction level: the 56001's instruction set (not the DSP56002's INC,
 * DEC, DEBUG, DEBUGcc, MPY/MAC #n: those are illegal here), each
 * instruction's documented cycles (the DSP56K Family Manual's tables A-6 to
 * A-14) with the bus control register's wait states, the data ALU exact to
 * the bit (fractional multiply, 56-bit accumulate, convergent rounding,
 * scaling, limiting, the CCR) [3], the AGU's linear, modulo and
 * reverse-carry arithmetic, the 15-level system stack, DO and REP loops, a
 * change of OMR's memory map taking effect two and three instructions
 * later [5 (2)], fast and long interrupts with their priorities [6]. Not
 * modelled (2026-12-07): an AGU register written by a move being seen one
 * instruction late by address generation [5 (1)] (programs from Motorola's
 * assembler avoid relying on it), the interrupt mask's latency, port A's
 * contention between program and data fetches [4.5]. Checked against
 * Motorola's SIM56000 (test/diff_sim.py, 2026-12-07); what still differs
 * besides those: on a DO loop's last pass the instructions at LA-1 and LA
 * already see LF, LA, LC, SP restored (the end is taken at LA's fetch), a REP
 * at LA-2 repeating a multi-cycle instruction (SIM56000 ends the loop early),
 * OMR's data map (one instruction late here as UM 8.1.1 says, at once in
 * SIM56000), and reserved encodings (duplicate destinations, reserved bits).
 *
 * Time is counted in oscillator clocks (an instruction cycle is 2), since
 * power-on: `clk`. dsp56k_run() runs instructions until `until`.
 *
 * Memory: the internal RAMs and ROMs (P: 512 words, X: and Y: 256 words
 * each, the X and Y data ROMs at $100-$1FF when OMR's DE is set, the 32-word
 * bootstrap ROM in mode 1) and the on-chip peripherals (X:$FFC0-$FFFF) are
 * the core's own. External memory goes through a table of 256-word pages
 * per space (a host pointer to 256 words, 24 bits used in each uint32_t),
 * NULL to the bus callbacks: I/O (Y:$FFC0-$FFFF on both machines' DSPs) and
 * anything else the machine handles itself. Pages may alias each other (the
 * Indigo's one SRAM is X:, Y: and P: at once): every instruction is fetched
 * from memory and its decoded form (kept by address, `ops`) used only while
 * it is the same word, so a write through any page, a host CPU's write or a
 * DMA into the memory is seen without telling the core.
 *
 * Speed (2026-12-08; the Tab5's P4 runs ~0.8 RISC-V instructions a clock
 * whatever the code's place: what counts is how many): dsp56k_run() takes
 * the full step (arbitration, vectors, REP, WAIT, the idle wait, OMR's
 * delays, trace) only while `attn` says something may need it, which
 * everything that can make an interrupt due or change the mask sets (SR,
 * the peripherals, a pending source, the machine's calls); otherwise words
 * run straight on by their decoded forms: the parallel moves' common forms
 * (X:/Y: by register indirect, absolute and short absolute each its own),
 * MOVEP (to and from an on-chip peripheral its own), JCLR/JSET, JMP/JSR/
 * Jcc/JScc to an address or by register indirect, MOVEC to and from M0-M7,
 * NOP, the rest by the reference's. The loop keeps the clock and the
 * instruction count in registers and the run's fields within the first 2 KB
 * of dsp56k_t (one load each: run_fast()'s far ones took three); a fresh
 * decoded-word table holds W24 everywhere (a word that matches runs by the
 * reference: one compare tells a decoded word). Interrupts and the idle wait
 * alone take a short path of their own (a fast interrupt's two words by
 * their decoded forms, a word that can't jump without the length check).
 * Wait states and port A by page, worked out when the OMR, BCR or map
 * changes. In DSP56K_JIT builds a machine may add the translator (below):
 * the bench's synthesizer 61 P4 clocks a DSP instruction instead of 231. `reference` (the tests) runs every word by the reference
 * instead: test/runcheck.c compares random programs with outside events
 * both ways, test/insncheck.c each word (a quarter of them with an absolute
 * or immediate effective address: rare at random). dsp56k_bench.h measures
 * the Indigo's two loads.
 *
 * Peripherals [7]: the host interface (both sides: the DSP's HCR/HSR/HRX/
 * HTX, the host's eight byte registers, host commands, the HREQ pin), the
 * SSI at the word level (the machine delivers frames or time slots with
 * external clocks), the SCI (its timer interrupt; bytes in and out), ports B
 * and C as general-purpose pins, the IPR and BCR. Not yet: the host
 * interface's DMA modes, the SSI's internal clock.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Memory spaces */
enum { DSP56K_X, DSP56K_Y, DSP56K_P };

#define DSP56K_PAGE_SHIFT   8
#define DSP56K_PAGE_WORDS   (1u << DSP56K_PAGE_SHIFT)       /* 256 */
#define DSP56K_PAGES        (65536u >> DSP56K_PAGE_SHIFT)   /* 256 per space */
#define DSP56K_WORD_MASK    0x00FFFFFFu

/* SR: MR (high byte) and CCR (low byte). The 56001 has no S (bit 7) and no
 * DM (bit 14): the DSP56002's. Bits 7, 12, 14 read 0 [UM 6.4.2].
 */
enum {
    DSP56K_C = 0x0001, DSP56K_V = 0x0002, DSP56K_Z = 0x0004, DSP56K_N = 0x0008,
    DSP56K_U = 0x0010, DSP56K_E = 0x0020, DSP56K_L = 0x0040,
    DSP56K_I0 = 0x0100, DSP56K_I1 = 0x0200,         /* interrupt mask */
    DSP56K_S0 = 0x0400, DSP56K_S1 = 0x0800,         /* scaling mode */
    DSP56K_T = 0x2000,                              /* trace */
    DSP56K_LF = 0x8000,                             /* loop flag */
};
#define DSP56K_SR_MASK  0xAF7Fu

/* OMR (only these bits; the 56001 has no stack extension bit) [UM 6.4.3] */
enum {
    DSP56K_MA = 0x01, DSP56K_MB = 0x02,             /* operating mode 0-3 */
    DSP56K_DE = 0x04,                               /* data ROMs enabled */
    DSP56K_SD = 0x40,                               /* STOP delay */
    DSP56K_EA = 0x80,                               /* BS/WT instead of BR/BG */
};
#define DSP56K_OMR_MASK 0xC7u

/* SP: the stack pointer (bits 3-0), stack error (4), underflow (5) */
enum { DSP56K_SP_SE = 0x10, DSP56K_SP_UF = 0x20 };

/* Exception vectors (P: addresses, two words each) [UM Table 8-2] */
enum {
    DSP56K_VEC_RESET = 0x00, DSP56K_VEC_STACK = 0x02, DSP56K_VEC_TRACE = 0x04,
    DSP56K_VEC_SWI = 0x06, DSP56K_VEC_IRQA = 0x08, DSP56K_VEC_IRQB = 0x0A,
    DSP56K_VEC_SSI_RX = 0x0C, DSP56K_VEC_SSI_RX_EXC = 0x0E,
    DSP56K_VEC_SSI_TX = 0x10, DSP56K_VEC_SSI_TX_EXC = 0x12,
    DSP56K_VEC_SCI_RX = 0x14, DSP56K_VEC_SCI_RX_EXC = 0x16,
    DSP56K_VEC_SCI_TX = 0x18, DSP56K_VEC_SCI_IDLE = 0x1A, DSP56K_VEC_SCI_TIMER = 0x1C,
    DSP56K_VEC_NMI = 0x1E, DSP56K_VEC_HOST_RX = 0x20, DSP56K_VEC_HOST_TX = 0x22,
    DSP56K_VEC_HOST_CMD = 0x24,                     /* the default (HV = $12): 2 x HV */
    DSP56K_VEC_ILLEGAL = 0x3E,
};

/* Interrupt sources: bit (vector / 2) of `pending`; the host command's is
 * bit 18 whatever HV says (its vector is 2 x HV) */
#define DSP56K_SRC(vec)     (1u << ((vec) >> 1))
#define DSP56K_SRC_HC       (1u << 18)

/* Host interface registers as the host sees them (HA2-HA0) [UM 10.2.3] */
enum {
    DSP56K_HOST_ICR = 0, DSP56K_HOST_CVR = 1, DSP56K_HOST_ISR = 2, DSP56K_HOST_IVR = 3,
    DSP56K_HOST_UNUSED = 4,                         /* reads $00 */
    DSP56K_HOST_RXH = 5, DSP56K_HOST_RXM = 6, DSP56K_HOST_RXL = 7,   /* TXH/TXM/TXL when written */
};

/* An SSI time slot (frame, in normal mode) given to or by the machine */
enum {
    DSP56K_SSI_RX_VALID = 0x01,                     /* a word was received in this slot */
    DSP56K_SSI_FIRST = 0x02,                        /* the frame's first slot (TFS/RFS) */
    DSP56K_SSI_RX_ONLY = 0x04,                      /* the receiver's clock alone (asynchronous mode:
                                                       SC0/SC1 apart from SCK/SC2): TX and TFS untouched */
    DSP56K_SSI_TX_VALID = 0x10,                     /* returned: STD drove a word (else high-Z: TSR) */
    DSP56K_SSI_TX_UNDERRUN = 0x20,                  /* returned: TUE, the last word sent again */
};

typedef struct dsp56k dsp56k_t;

#define DSP56K_OPS  512                             /* decoded words kept in dsp56k_t itself (ops_own) */
#define DSP56K_OPS_FULL 65536                       /* a machine's table, one a P: address (dsp56k_set_ops()) */

typedef struct {
    /* External memory the page table leaves NULL (24-bit words; addr is the
     * DSP's 16-bit address in that space). Y:$FFC0-$FFFF on both machines:
     * the Indigo's HPC1.5 DSP registers, the Falcon's (none known yet).
     * The core adds the BCR's wait states; a callback may add more (the WT
     * pin) to `wait`.
     */
    uint32_t (*read)(void *ctx, int space, uint16_t addr);
    void (*write)(void *ctx, int space, uint16_t addr, uint32_t v);

    /* Ports B (0) and C (1) as general-purpose pins: an output changed
     * (the pins' levels as driven, with the direction register), and the
     * input pins' levels when the program reads PBD/PCD. Pins the host
     * interface, SSI or SCI own aren't GPIO and don't appear here.
     */
    void (*port_out)(void *ctx, int port, uint16_t levels, uint16_t ddr);
    uint16_t (*port_in)(void *ctx, int port);

    /* The host interface's HREQ pin changed (asserted: the host should
     * read or write) */
    void (*hreq)(void *ctx, bool asserted);

    /* SSI output flags OF0/OF1 (SC0/SC1 as outputs in synchronous mode) */
    void (*ssi_flags)(void *ctx, unsigned of);

    /* SCI: a byte (9 bits with the multidrop/parity bit) sent on TXD */
    void (*sci_tx)(void *ctx, uint16_t data);

    void *ctx;
} dsp56k_bus_t;

/* An accumulator: the 56-bit value in bits 63-8 (A2:A1:A0:00), so A1 is the
 * high word's low 24 bits and A2 its top byte (read sign-extended), A0 the
 * low word's top 24 bits; an overflow out of 56 bits is a 64-bit signed
 * overflow, and "extension in use" a look at the high word only [9.5].
 * Little-endian hosts.
 */
typedef union {
    int64_t v;
    struct { uint32_t lo; int32_t hi; };
} dsp56k_acc_t;

struct dsp56k {
    /* ---- Data ALU ---- */
    dsp56k_acc_t a, b;
    int32_t x0, x1, y0, y1;         /* 24-bit, sign-extended to 32 bits */

    /* ---- AGU ---- */
    uint16_t r[8], n[8], m[8];      /* m: $FFFF linear, $0000 reverse carry, M-1 modulo M */

    /* ---- Program controller ---- */
    uint16_t pc;                    /* the next instruction */
    uint16_t sr;
    uint8_t omr;
    uint8_t sp;                     /* SP with SE and UF */
    uint16_t la, lc;
    uint16_t ssh[16], ssl[16];      /* the system stack: locations 1-15 (0: not implemented, reads 0) */
    uint8_t mode_pins;              /* MODB:MODA, sampled when RESET is released */
    bool in_reset;                  /* RESET held: nothing runs */
    uint8_t wait_state;             /* 0 running, 1 WAIT, 2 STOP */
    uint8_t omr_data_delay;         /* steps until a new OMR's map reaches data accesses (0: done) */
    uint8_t omr_fetch_delay;        /* ... and program fetches [5 (2)] */
    uint8_t map_omr;                /* the OMR the data pages were built for */

    /* ---- REP ---- */
    uint32_t rep_count;             /* REP's count for the next instruction (0: no REP; LC 0: 65,536) */
    uint16_t rep_lc;                /* the LC to restore (the manual's TEMP) */

    /* ---- Interrupts ---- */
    uint32_t pending;               /* latched sources (edges, SWI, illegal, stack error, trace, timers):
                                       bit (vector / 2); peripherals' level requests are worked out
                                       from their flags at each arbitration */
    bool irqa, irqb;                /* the pins (true: low, asserted) */
    uint8_t in_vector;              /* 1 or 2: running an interrupt's first or second vector word */
    uint16_t vec_addr;              /* the vector being run */
    uint16_t vec_return;            /* the interrupted program's next instruction */
    uint8_t vec_ipl;                /* its level (3: non-maskable) */
    bool vec_long;                  /* a JSR in the vector made it a long interrupt */
    uint32_t *ops;                  /* the short way's decoded words: the word | how it runs << 24, by
                                       address (dsp56k.c's decode(); a different word there: decoded again):
                                       ops_own, or the machine's (dsp56k_set_ops()) */
    uint32_t ops_mask;

    /* ---- Time ---- */
    uint64_t clk;                   /* oscillator clocks since power-on */
    uint64_t until;                 /* dsp56k_run() stops before an instruction at or after this */
    uint64_t next_timer;            /* the SCI timer's next tick (UINT64_MAX: off) */
    uint64_t frame_next;            /* the SSI's next frame on the machine's clock (dsp56k_ssi_frames(); UINT64_MAX:
                                       none) */
    uint64_t frame_step;            /* its period (32.32) */
    uint32_t frame_frac;
    void (*frame)(void *ctx);       /* the machine's, called at each (bus.ctx) */
    uint32_t wait;                  /* bus callbacks: extra clocks for the access (the WT pin) */
    bool spin;                      /* the instruction jumped to itself polling an on-chip register (or
                                       JMP *): nothing changes before the next event, its time passes */
    bool reference;                 /* tests: every instruction by execute() (the decoded forms compared
                                       against it: test/runcheck.c, insncheck.c) */
    bool attn;                      /* the next instruction takes the full step: an interrupt may be due
                                       or the mask changed (SR, the peripherals, a pending source, the
                                       machine's calls), REP, a vector, WAIT/STOP, the idle wait, OMR's
                                       delays, trace; else dsp56k_run() only fetches and runs */
    uint64_t idle_clk;              /* dsp56k_idle_until(): the machine's loop at idle_pc waits until
                                       then while A is idle_a (0: no such loop) */
    int64_t idle_a;
    uint16_t idle_pc;
    uint32_t cyc;                   /* the instruction being run: its clocks so far */
    uint8_t ws[4];                  /* the BCR's wait states: X, Y, P, I/O (dsp56k_set_bcr()) */
    uint8_t scale;                  /* SR's S1:S0 (0 none, 1 down, 2 up, 3 reserved: as none) */
    uint32_t insns;                 /* instructions run (statistics) */
    uint32_t illegal_seen;          /* illegal or reserved words run (statistics) */

    /* ---- On-chip peripherals (X:$FFC0-$FFFF) ---- */
    uint16_t bcr, ipr;
    uint16_t pbc, pbddr, pbd;       /* port B: host interface or GPIO */
    uint16_t pcc, pcddr, pcd;       /* port C: SCI, SSI or GPIO, pin by pin */
    struct {                        /* host interface [UM 10.2] */
        uint8_t hcr, hsr;           /* DSP side */
        uint8_t icr, cvr, isr, ivr; /* host side */
        uint32_t hrx, htx;          /* the DSP's receive and transmit registers */
        uint8_t rx[3], tx[3];       /* the host's RXH/RXM/RXL, TXH/TXM/TXL */
        bool hreq;
    } hi;
    struct {                        /* SSI [UM 11.3] */
        uint16_t cra, crb;
        uint8_t sr;                 /* SSISR */
        uint32_t rx, tx;            /* RX and TX registers */
        uint32_t last_tx;           /* the word sent last (an underrun sends it again) */
        bool tsr;                   /* TSR written since the last slot (high-Z) */
        bool tx_live;               /* the transmitter enabled for this frame: TE set at its frame sync */
    } ssi;
    struct {                        /* SCI [UM 11.2] */
        uint16_t scr, sccr;
        uint8_t ssr;
        uint16_t srx, stx;
        uint8_t stxa;
    } sci;
    uint32_t vec_w[32];             /* the vector words last run (by address; their lengths in vec_n) */
    uint8_t vec_n[32];
    uint16_t lvl_ipr;               /* the IPR lvl[] was worked out for (arbitration) */
    uint32_t lvl[3];                /* the maskable sources at levels 0-2 under that IPR */

    /* ---- Memory pages: the ones in use, the machine's map. Everything the
     * run touches comes first, the fetch's and the wait states' tables too:
     * within the 2 KB a RISC-V load reaches from d in one instruction ---- */
    uint8_t fws[DSP56K_PAGES];      /* a fetch's wait states by page for the OMR and BCR now */
    uint32_t *fpage[DSP56K_PAGES];          /* program fetches */
    uint8_t dws[3][DSP56K_PAGES];   /* a data access's (0xFF: Y:$FF00, I/O's from $FFC0: worked out) */
    uint8_t pa[3][DSP56K_PAGES];    /* data on port A by page (2: X:$FF00, the peripherals' from $FFC0;
                                       right after dws: the translator reaches both from one register) */
    uint32_t *rpage[3][DSP56K_PAGES];       /* data reads (internal memory, ROMs, external) */
    uint32_t *wpage[3][DSP56K_PAGES];       /* data writes (NULL for the ROMs: dropped) */
    uint32_t *ext[3][DSP56K_PAGES];         /* dsp56k_map(): external memory (NULL: the bus) */
    struct dsp56k_jit *jit;         /* the translator (dsp56k_jit_init(); NULL: off) */
    uint32_t *code_mem;             /* dsp56k_code_memory(): external memory blocks may be made from */
    uint32_t code_words;
    dsp56k_bus_t bus;

    uint32_t ops_own[DSP56K_OPS];   /* ops when the machine gives none (dsp56k_set_ops()) */

    /* ---- On-chip memory ---- */
    uint32_t pram[512];             /* P:$0000-$01FF (modes 0-2) */
    uint32_t xram[256], yram[256];  /* X:, Y: $0000-$00FF */
    uint32_t boot_page[256];        /* the bootstrap ROM repeated (mode 1's P: reads of $0000-$01FF) */

    /* The debugger (emudbg.h): before an instruction whose P: address has
     * its bit set in dbg_map, dsp56k_run() calls emudbg_hit() with dbg (NULL:
     * never). Not wired yet.
     */
    const uint8_t *volatile dbg_map;
    void *dbg;
};

/* Set up: memory unmapped (every page NULL: the bus), held in reset with
 * mode pins 0 */
void dsp56k_init(dsp56k_t *d, const dsp56k_bus_t *bus);

/* The translator (dsp56k_jit.c, in builds with DSP56K_JIT: the ESP32-P4's
 * and the host's tests, which run its code through rvjit's host/rvsim.c):
 * straight runs of code in the internal P: RAM ($0000-$01FF, operating
 * modes 0 and 2) and in the external memory the machine names
 * (dsp56k_code_memory()) into RISC-V, the commonest parallel moves and ALU
 * operations and MOVEC to and from M0-M7 by code of their own (an address
 * the word holds with its page's wait states, worked out as it's
 * translated), any other word that can't jump by the core's own code from
 * within the block; a block ends before a word that
 * may jump, after a plain JMP and at a DO loop's end, goes on into the next
 * block by itself (the loop's start, the JMP's target, the next address) and
 * takes the SSI's frames inside (dsp56k_ssi_frames()), and leaves at any
 * instruction where the run would stop otherwise (its end, the SCI timer's
 * tick, `attn`), so a run comes out the same as without it, clock for
 * clock. A write into the internal
 * P: RAM or into external memory a block was made from (the core's own
 * writes there go the slow way; the machine's it reports, dsp56k_wrote())
 * drops the blocks made from that word; a word the program itself keeps
 * writing so (code it patches: IRIX's hdsp.lod sets the target of a JMP
 * before each DMA) is left out of blocks from then on; a new map, OMR or
 * BCR drops them all. dsp56k_jit_init() after dsp56k_init() (and dsp56k_set_ops()):
 * state of dsp56k_jit_state_bytes(), code space (executable: the P4's
 * PSRAM through the cache will do, aligned to its line; 256 KB or more).
 * False (nothing changed) without DSP56K_JIT or with too little room.
 */
typedef struct {
    uint32_t blocks, translations, drops, flushes;
    uint64_t runs, insns;           /* blocks entered by the dispatcher, instructions run in blocks */
    uint64_t helped;                /* of those, run by the core's code from within a block */
    uint64_t chained, frames;       /* blocks gone on to from a block; SSI frames taken inside blocks */
    uint32_t rewritten;             /* P: words the program writes itself, left out of blocks */
} dsp56k_jit_stats_t;
uint32_t dsp56k_jit_state_bytes(void);
bool dsp56k_jit_init(dsp56k_t *d, void *state, void *code, uint32_t code_bytes);
void dsp56k_jit_stats(const dsp56k_t *d, dsp56k_jit_stats_t *st);
/* (Tests, DSP56K_JIT builds: the word at the PC as a block of its own, run;
 * its clocks, or -1: no block can be made for it) */
int dsp56k_jit_step(dsp56k_t *d);

/* Map `words` words of external memory (a multiple of 256, page aligned)
 * from DSP address `addr` in `space` to host memory (24 bits used per
 * uint32_t), or back to the bus with host NULL. Pages may alias.
 */
void dsp56k_map(dsp56k_t *d, int space, uint32_t addr, uint32_t words, uint32_t *host);

/* External memory the translator may make blocks from (DSP56K_JIT builds;
 * otherwise kept and unused): `words` (at most 65,536) from host, which
 * dsp56k_map() gives P: pages of from host + a multiple of 256 (others
 * aren't taken). The core sees its own writes there; every other write
 * into it (a host CPU's, a DMA's) the machine reports with dsp56k_wrote(),
 * between runs or from a bus callback. A page a block was made from takes
 * the core's data writes the slow way until the map, OMR or BCR changes.
 * host NULL: none (the internal P: RAM alone, as before).
 */
void dsp56k_code_memory(dsp56k_t *d, uint32_t *host, uint32_t words);
void dsp56k_wrote_code(dsp56k_t *d, const uint32_t *host, uint32_t words);
static inline void dsp56k_wrote(dsp56k_t *d, const uint32_t *host, uint32_t words)
{
    if (d->jit && d->code_words && host < d->code_mem + d->code_words && host + words > d->code_mem) {
        dsp56k_wrote_code(d, host, words);
    }
}

/* A table for the decoded words, one a P: address (DSP56K_OPS_FULL words,
 * the machine's: 256 KB; PSRAM will do). Without one the core keeps 512 in
 * its own state, shared by address: IRIX's hdsp.lod (P:$D000-$EFFF and the
 * internal P: RAM) decoded 44% of its words again while it played sound.
 * After dsp56k_init(); NULL: its own again */
void dsp56k_set_ops(dsp56k_t *d, uint32_t *ops);

/* The BCR (X:$FFFE), as a write there would set it: its wait states */
void dsp56k_set_bcr(dsp56k_t *d, uint16_t bcr);

/* The RESET pin. Asserted: the hardware reset's state [UM 8.3] (M registers
 * $FFFF, IPR 0, BCR $FFFF, SP 0, SR $0300, OMR's DE/SD/EA 0, peripherals in
 * reset, their pins general-purpose inputs) and nothing runs. Released: the
 * operating mode from the mode pins (MODB:MODA, 0-3), the first instruction
 * at P:$E000 in mode 2, else P:$0000 (mode 1: the bootstrap ROM's).
 */
void dsp56k_set_reset(dsp56k_t *d, bool asserted, int mode_pins);

/* Run instructions (and interrupts) until d->until; WAIT and STOP spend
 * the time to the next interrupt or `until`. Bus callbacks may end the run
 * early with dsp56k_end_run().
 */
void dsp56k_run(dsp56k_t *d);

/* (Tests: one instruction the run's short way, by its decoded form: no
 * arbitration, vectors, REP, WAIT; its clocks) */
int dsp56k_fast_step(dsp56k_t *d);

/* One instruction (with a REP, the whole repeat; a fast interrupt's two
 * words; or a wait); its clocks */
int dsp56k_step(dsp56k_t *d);

/* A machine's word on a loop whose code it has matched (from a bus callback
 * as the loop reads the machine's counter, or between runs): the loop
 * starting at P:pc does nothing but wait for that counter to pass a value
 * worked out from accumulator A, and the machine knows the clock it will:
 * clk. Whenever the core is at pc between instructions with A unchanged,
 * nothing to take and clk not reached, the time passes at once (to clk,
 * the run's end or the SCI timer: whole turns of the loop, not run).
 * Interrupts are taken as usual and return to pc, where the wait goes on;
 * a change to A, reaching clk, or a reset ends it, and the loop runs again
 * (its next read lets the machine say it again). Esp32sgi's Indigo: the
 * 1 ms round of IRIX's hdsp.lod polling HPC1.5's COUNTER, 6 instructions
 * every SSI word otherwise (most of what the DSP runs while IRIX idles).
 */
static inline void dsp56k_idle_until(dsp56k_t *d, uint16_t pc, uint64_t clk)
{
    d->idle_pc = pc;
    d->idle_clk = clk;
    d->idle_a = d->a.v;
    d->attn = true;
}

/* From bus callbacks during dsp56k_run(): stop after this instruction */
static inline void dsp56k_end_run(dsp56k_t *d)
{
    d->until = 0;
    d->attn = true;
}

/* The same at clk (the first instruction boundary at or past it), if that
 * comes before the run's end: `until` lowered with `attn`, so the short
 * way and the translator's blocks look at it at once, as dsp56k_step()'s
 * caller does (lowered alone, each would end the run at its own next look:
 * esp32sgi's DMA ends 6 clocks apart, 2026-12-09) */
static inline void dsp56k_end_run_at(dsp56k_t *d, uint64_t clk)
{
    if (clk < d->until) {
        d->until = clk;
        d->attn = true;
    }
}

/* The external interrupt pins (asserted = low). IRQA/IRQB are level or
 * falling-edge triggered as the IPR says. NMI: its edge.
 */
void dsp56k_set_irqa(dsp56k_t *d, bool asserted);
void dsp56k_set_irqb(dsp56k_t *d, bool asserted);
void dsp56k_nmi(dsp56k_t *d);

/* The host interface from the host's side (port B as host interface). Call
 * them between runs, with the DSP run up to the host's present (the
 * transfers between the two sides are immediate [7.1]): reg is HA2-HA0
 * (DSP56K_HOST_*).
 */
uint8_t dsp56k_host_read(dsp56k_t *d, int reg);
void dsp56k_host_write(dsp56k_t *d, int reg, uint8_t v);

/* SSI with external clocks: the machine's frame (normal mode) or time slot
 * (network mode) ends now. rx is the word shifted in on SRD (MSB-aligned to
 * the word length, flags DSP56K_SSI_RX_VALID, DSP56K_SSI_FIRST at frame
 * sync); returns the word STD sent in it, with *tx_flags. With
 * DSP56K_SSI_RX_ONLY a slot of the receiver's own clock (the Falcon's
 * handshake transfers from DMA): the transmitter and TFS untouched, RFS by
 * DSP56K_SSI_FIRST, nothing sent.
 */
uint32_t dsp56k_ssi_slot(dsp56k_t *d, uint32_t rx, unsigned rx_flags, unsigned *tx_flags);

/* The SSI's frames on a clock of the machine's (the Indigo's codec drives
 * the frame sync): frame(ctx) is called at the first instruction boundary
 * at or past each frame's clock, `next` then every `period` DSP clocks
 * (32.32 fixed point), and calls dsp56k_ssi_slot() as the machine would
 * between runs; the run goes on across them (its slices needn't stop at
 * each word: 96,000 a second on the Indigo). Not between a fast
 * interrupt's two words; while RESET is held none (those due then are
 * dropped: the next a period after the reset's run). frame NULL: none.
 * dsp56k_ssi_frames_due(): those due now (a machine at a run's end).
 * dsp56k_ssi_slot() sets `attn` only with the SSI's interrupts enabled in
 * CRB (a frame makes nothing else due).
 */
void dsp56k_ssi_frames(dsp56k_t *d, void (*frame)(void *ctx), uint64_t next, uint64_t period_q32);
void dsp56k_ssi_frames_due(dsp56k_t *d);

/* SCI: a frame received on RXD (8 or 9 bits as SCR's format says) */
void dsp56k_sci_receive(dsp56k_t *d, uint16_t data);

/* Memory as the DSP sees it now (the OMR's map), without side effects:
 * peripherals and bus pages read 0 (peek) and are left alone (poke).
 */
uint32_t dsp56k_peek(const dsp56k_t *d, int space, uint16_t addr);
void dsp56k_poke(dsp56k_t *d, int space, uint16_t addr, uint32_t v);

/* An accumulator (0 A, 1 B) as a sign-extended 56-bit value, and back */
static inline int64_t dsp56k_acc(const dsp56k_t *d, int which)
{
    return (which ? d->b.v : d->a.v) >> 8;
}
void dsp56k_set_acc(dsp56k_t *d, int which, int64_t v56);

/* The data ROMs and the bootstrap ROM (dsp56k_rom.c): X:$0100-$01FF (mu-law
 * then A-law), Y:$0100-$01FF (sine), P:$0000-$001F in mode 1 */
extern const uint32_t dsp56k_xrom[256], dsp56k_yrom[256], dsp56k_bootrom[32];

/* The instruction at P:addr as text, as Motorola's assembler writes it
 * ("MAC X0,Y0,A X:(R0)+,X0 Y:(R4)+,Y0"; upper case, $ hex) through
 * dsp56k_peek(); its length in words (1 or 2)
 */
int dsp56k_disassemble(const dsp56k_t *d, uint16_t addr, char *buf, int len);
int dsp56k_disassemble_words(uint32_t w0, uint32_t w1, uint16_t addr, char *buf, int len);
/* An instruction word's length in words (1 or 2) */
int dsp56k_insn_words(uint32_t w0);

#ifdef DSP56K_PATHSTAT
/* A measurement build's counts (DSP56K_PATHSTAT): where the SSI's frames
 * come and the host CPU's clocks dsp56k_run() spends by path (the P4's cycle
 * counter; the host's TSC). Read and cleared by dsp56k_pathstat() */
enum {
    DSP56K_PS_F_BLOCK,              /* frames taken inside a block (jit_more()) */
    DSP56K_PS_F_IDLE,               /* at the idle wait's start (dsp56k_idle_until()) */
    DSP56K_PS_F_WAIT,               /* in WAIT/STOP */
    DSP56K_PS_F_EDGE,               /* the PC at a block's entry (a block ran into it and left) */
    DSP56K_PS_F_OUT,                /* the PC outside blocks */
    DSP56K_PS_F_STEP,               /* inside step() */
    DSP56K_PS_F_N
};
enum {
    DSP56K_PS_C_RUN,                /* dsp56k_run() whole */
    DSP56K_PS_C_FRAMES,             /* frames() between its paths (the machine's callback) */
    DSP56K_PS_C_INT_IDLE,           /* interrupts() entered at the idle wait's start */
    DSP56K_PS_C_INT,                /* interrupts() otherwise */
    DSP56K_PS_C_STEP,               /* step() */
    DSP56K_PS_C_FAST,               /* run_fast(): the blocks, words outside them, the dispatcher */
    DSP56K_PS_C_BLOCKS,             /* of which in blocks (frames taken there too) */
    DSP56K_PS_C_WORDS,              /* of which words outside blocks (jit_words()) */
    DSP56K_PS_C_N
};
typedef struct {
    uint64_t frames[DSP56K_PS_F_N];
    uint64_t clocks[DSP56K_PS_C_N];
    uint64_t runs, int_calls[2], taken[2];          /* dsp56k_run()s; interrupts() calls (idle, not) and
                                                       interrupts taken in them */
    uint64_t fast, masked;                          /* idle_frames(): fast interrupts by its own code; SSI
                                                       requests it found masked */
} dsp56k_pathstat_t;
void dsp56k_pathstat(dsp56k_pathstat_t *out, bool clear);
#endif
