/*
 * Host-side checks of the Musashi build used by the emulator.
 * Build and run: make -C components/musashi/test
 */
#include <stdio.h>
#include <string.h>
#include "m68k.h"

#define RAM_SIZE        0x10000
#define BERR_BASE       0xFF8000    /* reads here raise a bus error */
#define IO_TIMESLICE    0xF00000    /* writes here end the timeslice */

static unsigned char ram[RAM_SIZE];
static unsigned int last_ack_level;
static int ack_vector;
static int failures;
static int berr_writes, halts;     /* writes that faulted; double faults */

#define CHECK(cond, ...) do { \
    if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static unsigned int rd16(unsigned int a) { return (ram[a] << 8) | ram[a + 1]; }
static unsigned int rd32(unsigned int a) { return (rd16(a) << 16) | rd16(a + 2); }
static void wr16(unsigned int a, unsigned int v) { ram[a] = v >> 8; ram[a + 1] = v; }
static void wr32(unsigned int a, unsigned int v) { wr16(a, v >> 16); wr16(a + 2, v); }

static int data_reads;              /* (counted for the fetch callbacks' check) */
unsigned int m68k_read_memory_8(unsigned int a)
{
    data_reads++;
    if (a >= BERR_BASE && a < BERR_BASE + 0x1000) m68k_bus_error(a, 0);
    return a < RAM_SIZE ? ram[a] : 0;
}
unsigned int m68k_read_memory_16(unsigned int a)
{
    data_reads++;
    if (a >= BERR_BASE && a < BERR_BASE + 0x1000) m68k_bus_error(a, 0);
    return a < RAM_SIZE ? rd16(a) : 0;
}
unsigned int m68k_read_memory_32(unsigned int a)
{
    data_reads++;
    if (a >= BERR_BASE && a < BERR_BASE + 0x1000) m68k_bus_error(a, 0);
    return a < RAM_SIZE ? rd32(a) : 0;
}

#ifdef M68K_FETCH_CALLBACKS
/* Program space's reads (M68K_FETCH_CALLBACKS): counted, and whether one
 * read FETCH_MARK (a PC-relative operand) */
#define FETCH_MARK      0x1012
static int fetches, fetched_mark;
unsigned int m68k_fetch_memory_8(unsigned int a)
{
    fetches++;
    fetched_mark |= a == FETCH_MARK;
    return a < RAM_SIZE ? ram[a] : 0;
}
unsigned int m68k_fetch_memory_16(unsigned int a)
{
    fetches++;
    fetched_mark |= a == FETCH_MARK;
    return a < RAM_SIZE ? rd16(a) : 0;
}
unsigned int m68k_fetch_memory_32(unsigned int a)
{
    fetches++;
    fetched_mark |= a == FETCH_MARK;
    return a < RAM_SIZE ? rd32(a) : 0;
}
#endif
unsigned int m68k_read_disassembler_16(unsigned int a) { return a < RAM_SIZE ? rd16(a) : 0; }
unsigned int m68k_read_disassembler_32(unsigned int a) { return a < RAM_SIZE ? rd32(a) : 0; }
static int writes16, writes32;      /* (counted for the MOVEM check) */
void m68k_write_memory_8(unsigned int a, unsigned int v)
{
    if (a >= BERR_BASE && a < BERR_BASE + 0x1000) { berr_writes++; m68k_bus_error(a, 1); }
    if (a < RAM_SIZE) ram[a] = v;
}
void m68k_write_memory_16(unsigned int a, unsigned int v)
{
    writes16++;
    if (a == IO_TIMESLICE) { m68k_end_timeslice(); return; }
    if (a >= BERR_BASE && a < BERR_BASE + 0x1000) { berr_writes++; m68k_bus_error(a, 1); }
    if (a < RAM_SIZE) wr16(a, v);
}
void m68k_write_memory_32(unsigned int a, unsigned int v)
{
    writes32++;
    if (a >= BERR_BASE && a < BERR_BASE + 0x1000) { berr_writes++; m68k_bus_error(a, 1); }
    if (a < RAM_SIZE) wr32(a, v);
}

/* The machine hooks (m68kconf.h): not used here */
int m68k_host_illegal(int opcode)
{
    return 0;
}

void m68k_host_halted(void)
{
    halts++;
}

void m68k_host_exception(unsigned int vector)
{
}

#ifdef M68K_HOST_LOOP
/* The machine's own loop (m68kconf.h), the plain way: every check runs
 * through it, Musashi's own loop only for odd PCs */
static int host_runs, host_instructions;
int m68k_host_run(void)
{
    unsigned int *pc = m68k_loop.pc, *ppc = m68k_loop.ppc, *ir = m68k_loop.ir;
    void (**handlers)(void) = *m68k_loop.handlers;
    const unsigned char *cycles = *m68k_loop.cycles;
    host_runs++;
    do {
        unsigned int a = *pc;
        if (a & 1) {
            return 1;
        }
        *ppc = a;
        *pc = a + 2;
        unsigned int op = m68k_read_memory_16(a & 0xFFFFFF);
        *ir = op;
        handlers[op]();
        *m68k_loop.remaining -= cycles[op];
        host_instructions++;
    } while (*m68k_loop.remaining > 0 && !*m68k_loop.tracing);
    return 1;
}
#endif

static int int_ack(int level)
{
    last_ack_level = level;
    m68k_set_irq(0);
    return ack_vector;
}

/* Load code at 0x1000 and reset into it; vectors point at STOP stubs */
static void load(const unsigned short *code, int words)
{
    memset(ram, 0, sizeof(ram));
    wr32(0x000, 0x8000);            /* SSP */
    wr32(0x004, 0x1000);            /* PC */
    wr32(0x008, 0x0600);            /* bus error */
    wr32(0x00C, 0x0700);            /* address error */
    wr32(0x070, 0x0A00);            /* level 4 autovector (VBL) */
    wr32(0x100, 0x0900);            /* vector 64 (MFP) */
    for (unsigned int stub = 0x600; stub <= 0xA00; stub += 0x100) {
        wr16(stub, 0x4E72);         /* STOP #$2700 */
        wr16(stub + 2, 0x2700);
    }
    for (int i = 0; i < words; i++)
        wr16(0x1000 + i * 2, code[i]);
    m68k_pulse_reset();
    m68k_execute(1);                /* swallow the reset cycles */
}

static unsigned int reg(m68k_register_t r) { return m68k_get_reg(NULL, r); }

static void test_cycles_and_timeslice(void)
{
    unsigned short code[110];
    int n = 0;
    for (int i = 0; i < 100; i++) code[n++] = 0x4E71;   /* NOP x100: 400 cycles */
    code[n++] = 0x33FC; code[n++] = 0x1234;             /* MOVE.W #$1234,$F00000.L: 20 cycles */
    code[n++] = 0x00F0; code[n++] = 0x0000;
    code[n++] = 0x4E71;
    load(code, n);

    int used = m68k_execute(100000);
    CHECK(used == 420, "end_timeslice: executed %d cycles, expected 420", used);
    CHECK(reg(M68K_REG_PC) == 0x1000 + 100 * 2 + 8, "PC %06x", reg(M68K_REG_PC));
}

/* ADDQ.W to an address register: 8 cycles on the 68000, as SUBQ.W (the
 * fork's table had 4) */
static void test_addq_an_cycles(void)
{
    unsigned short code[200];
    for (int i = 0; i < 200; i++) code[i] = 0x5248;      /* ADDQ.W #1,A0 */
    load(code, 200);
    m68k_set_reg(M68K_REG_A0, 0);
    m68k_execute(800);
    CHECK(reg(M68K_REG_A0) == 100, "addq.w #1,a0: %u in 800 cycles, expected 100 (8 each)", reg(M68K_REG_A0));
}

#ifdef M68K_FETCH_CALLBACKS
/* Opcodes, extension words and a PC-relative operand through the fetch
 * callbacks, the one absolute operand through the data ones */
static void test_fetch_reads(void)
{
    unsigned short code[] = {
        0x303A, 0x0010,                 /* move.w (16,pc),d0: $1012 */
        0x3238, 0x2000,                 /* move.w $2000.w,d1 */
        0x4E71,                         /* nop */
        0x33FC, 0x0000, 0x00F0, 0x0000, /* move.w #0,$F00000: the slice's end */
    };
    load(code, sizeof(code) / 2);
    wr16(FETCH_MARK, 0x1234);
    wr16(0x2000, 0x5678);
    fetches = fetched_mark = data_reads = 0;
    m68k_execute(1000);
    CHECK((reg(M68K_REG_D0) & 0xFFFF) == 0x1234 && (reg(M68K_REG_D1) & 0xFFFF) == 0x5678, "d0 %x d1 %x",
          reg(M68K_REG_D0), reg(M68K_REG_D1));
    CHECK(fetched_mark, "the PC-relative operand wasn't a fetch");
    CHECK(data_reads == 1, "%d data reads, expected 1 (move.w $2000.w)", data_reads);
    CHECK(fetches >= 8, "%d fetches, expected the 9 words' (and the operand)", fetches);
}
#endif

/* MOVEM.L to -(An): the 68000 (and the 68020, as before: esp32ami's
 * translator for its 68EC020 matches it) writes each register as two
 * words, the low one first, the 68030 a long at a time */
static void test_movem_pd_writes(int cpu030)
{
    unsigned short code[] = {
        0x48E0, 0xC000,                 /* movem.l d0-d1,-(a0) */
        0x33FC, 0x0000, 0x00F0, 0x0000, /* move.w #0,$F00000: the slice's end */
    };
    load(code, sizeof(code) / 2);
    m68k_set_reg(M68K_REG_A0, 0x3000);
    m68k_set_reg(M68K_REG_D0, 0x11223344);
    m68k_set_reg(M68K_REG_D1, 0x55667788);
    writes16 = writes32 = 0;
    m68k_execute(1000);
    CHECK(rd32(0x2FF8) == 0x11223344 && rd32(0x2FFC) == 0x55667788 && reg(M68K_REG_A0) == 0x2FF8,
          "movem.l: %08x %08x a0 %x", rd32(0x2FF8), rd32(0x2FFC), reg(M68K_REG_A0));
    if (cpu030) {
        CHECK(writes32 == 2 && writes16 == 1, "movem.l -(a0): %d long and %d word writes, expected 2 and 1", writes32, writes16);
    } else {
        CHECK(writes32 == 0 && writes16 == 5, "movem.l -(a0): %d long and %d word writes, expected 0 and 5", writes32, writes16);
    }
}

#if defined(M68K_68020) || defined(M68K_68030)
/* The 68881's and 68882's times: 100 passes of FADD.X FP0,FP1 and DBRA
 * (the manual's FADD, 56 clocks on a 68882 less 17 overlapping the one
 * before: 39 a pass with the DBRA; 51 on a 68881); an FDIV and then
 * integer instructions as long as the FDIV alone (they overlap its tail) */
static int fpu_loop_cycles(int fpu, int integer_after)
{
    unsigned short code[64];
    int n = 0;
    code[n++] = 0x7E63;                                 /* moveq #99,d7 */
    if (integer_after) {
        code[n++] = 0xF200; code[n++] = 0x00A0;         /* fdiv.x fp0,fp1 */
        for (int i = 0; i < integer_after; i++)
            code[n++] = 0x5280;                         /* addq.l #1,d0 */
    } else {
        code[n++] = 0xF200; code[n++] = 0x00A2;         /* fadd.x fp0,fp1 */
        code[n++] = 0x51CF; code[n++] = 0xFFFA;         /* dbra d7,fadd */
    }
    code[n++] = 0x33FC; code[n++] = 0x0000; code[n++] = 0x00F0; code[n++] = 0x0000;
    load(code, n);
    m68k_set_fpu(fpu);
    return m68k_execute(100000);
}

static void test_fpu_timing(void)
{
    int c882 = fpu_loop_cycles(2, 0), c881 = fpu_loop_cycles(1, 0);
    CHECK(c882 >= 3880 && c882 <= 3920, "100 x fadd + dbra on a 68882: %d clocks, expected ~3900", c882);
    CHECK(c881 >= 5080 && c881 <= 5120, "100 x fadd + dbra on a 68881: %d clocks, expected ~5100", c881);
    int fdiv1 = fpu_loop_cycles(2, 1), fdiv10 = fpu_loop_cycles(2, 10);
    CHECK(fdiv10 - fdiv1 < 9 * 4, "fdiv then 10 addq: %d clocks against %d with 1: its tail should overlap them",
          fdiv10, fdiv1);
}
#endif

static void test_bus_error(void)
{
    const unsigned short code[] = { 0x3039, 0x00FF, 0x8000, 0x4E71 };  /* MOVE.W $FF8000.L,D0 */
    load(code, 4);
    m68k_execute(1000);

    unsigned int sp = reg(M68K_REG_SP);
    CHECK(reg(M68K_REG_PC) == 0x604, "bus error: PC %06x, expected handler", reg(M68K_REG_PC));
    CHECK(sp == 0x8000 - 14, "bus error: SP %06x, expected 7-word 68000 frame", sp);
    CHECK((rd16(sp) & 0x17) == 0x15, "bus error: status %04x, expected read + supervisor data", rd16(sp));
    CHECK(rd32(sp + 2) == BERR_BASE, "bus error: access address %08x", rd32(sp + 2));
    CHECK(rd16(sp + 6) == 0x3039, "bus error: IR %04x", rd16(sp + 6));
    CHECK(rd16(sp + 8) == 0x2700, "bus error: SR %04x", rd16(sp + 8));
}

/* A write's bus error: MOVE sets its flags before the write, as a 68000
 * does (the frame's SR has them); with M68K_FAULT_ADDRESS the frame's
 * access address keeps its top byte (ULM's protection checksums both) */
static void test_bus_error_write(void)
{
    const unsigned short code[] = {
        0x49F9, 0x20FF, 0x8000,         /* LEA $20FF8000.L,A4 */
        0x72FF, 0x7000,                 /* MOVEQ #-1,D1; MOVEQ #0,D0 (Z) */
        0x1941, 0x0010,                 /* MOVE.B D1,$10(A4): N */
        0x4E71 };
    load(code, 8);
    m68k_execute(1000);

    unsigned int sp = reg(M68K_REG_SP);
    CHECK(reg(M68K_REG_PC) == 0x604, "write bus error: PC %06x, expected handler", reg(M68K_REG_PC));
    CHECK((rd16(sp) & 0x17) == 0x05, "write bus error: status %04x, expected write + supervisor data", rd16(sp));
#ifdef M68K_FAULT_ADDRESS
    CHECK(rd32(sp + 2) == 0x20FF8010, "write bus error: access address %08x, expected the top byte", rd32(sp + 2));
#else
    CHECK(rd32(sp + 2) == 0x00FF8010, "write bus error: access address %08x", rd32(sp + 2));
#endif
    CHECK(rd16(sp + 6) == 0x1941, "write bus error: IR %04x", rd16(sp + 6));
    CHECK(rd16(sp + 8) == 0x2708, "write bus error: SR %04x, expected MOVE's flags (N)", rd16(sp + 8));
}

/* A bus error while its frame is written (the stack pointer where writes
 * fault): the 68000 halts there. The frame's other words aren't written,
 * the slice ends with its time spent, and the CPU stays halted: Musashi's
 * loop ran on after the halt, an Atari ST's stack walking down through its
 * I/O registers (2026-12-01) */
static void test_double_fault(void)
{
    const unsigned short code[] = {
        0x2E7C, 0x00FF, 0x8010,         /* MOVEA.L #$FF8010,A7 (writes there fault) */
        0x3039, 0x00FF, 0x8000,         /* MOVE.W $FF8000.L,D0: a bus error */
        0x7201 };                       /* MOVEQ #1,D1: never runs (halted) */
    load(code, 7);
    m68k_set_reg(M68K_REG_D1, 0);
    berr_writes = halts = 0;
    int used = m68k_execute(1000);
    CHECK(halts == 1, "double fault: %d halts, expected 1", halts);
    CHECK(reg(M68K_REG_D1) == 0, "double fault: an instruction ran after the halt");
    CHECK(berr_writes == 1, "double fault: %d frame writes faulted, expected 1 (then halted)", berr_writes);
    CHECK(used == 1000, "double fault: the slice used %d cycles, expected all 1000", used);
    unsigned int pc = reg(M68K_REG_PC);
    CHECK(pc != 0x600 && pc != 0x604, "double fault: PC %06x at the bus error handler", pc);
    used = m68k_execute(1000);
    CHECK(used == 1000 && reg(M68K_REG_PC) == pc && halts == 1,
          "double fault: halted, then ran %d cycles to PC %06x", used, reg(M68K_REG_PC));
}

/* $F620-$F627, a 68040's MOVE16: an older CPU takes the line 1111
 * exception (the static table holds every CPU's handlers; TOS 1.00 calls
 * its own routines through line-F opcodes and $F624 ran as a MOVE16)
 */
#if defined(M68K_68020) || defined(M68K_68030)
/* FSAVE and FRESTORE through the other control addressing modes (2026-12-16:
 * TOS 3.06 resets the TT's 68882 with FRESTORE abs.l; only (An)+, -(An) and
 * FRESTORE (An) were taken, the rest logged and skipped): a null frame
 * restored from an absolute address resets the FPU, so FSAVE (d16,A0) then
 * writes a null frame; an idle frame restored PC-relative, FSAVE (A0) an
 * idle one
 */
static void test_fpu_save_restore(void)
{
    m68k_set_fpu(1);
    const unsigned short null_code[] = {
        0xF379, 0x0000, 0x2000,     /* frestore $2000.l */
        0xF328, 0x0010,             /* fsave $10(a0) */
        0x4E72, 0x2700,             /* stop #$2700 */
    };
    load(null_code, 7);
    wr32(0x02C, 0x0B00);            /* line 1111: stop there */
    wr16(0x0B00, 0x4E72);
    wr16(0x0B02, 0x2700);
    wr32(0x2000, 0);                /* a null frame */
    wr32(0x3010, 0xDEADBEEF);
    m68k_set_reg(M68K_REG_A0, 0x3000);
    m68k_execute(1000);
    CHECK(reg(M68K_REG_PC) != 0xB04, "FRESTORE abs.l / FSAVE (d16,An) took the line 1111 exception");
    CHECK(rd32(0x3010) == 0, "FSAVE (d16,An) after a null FRESTORE abs.l: %08x, expected a null frame",
          rd32(0x3010));

    const unsigned short idle_code[] = {
        0xF37A, 0x000E,             /* frestore $10(pc): the idle frame below */
        0xF310,                     /* fsave (a0) */
        0x4E72, 0x2700,             /* stop #$2700 */
        0, 0, 0,
        0x1F18, 0x0000,             /* $1010: a 68881 IDLE frame's first long */
    };
    load(idle_code, 10);
    wr32(0x02C, 0x0B00);
    wr16(0x0B00, 0x4E72);
    wr16(0x0B02, 0x2700);
    wr32(0x3000, 0xDEADBEEF);
    m68k_set_reg(M68K_REG_A0, 0x3000);
    m68k_execute(1000);
    CHECK(reg(M68K_REG_PC) != 0xB04, "FRESTORE (d16,PC) / FSAVE (An) took the line 1111 exception");
    CHECK(rd32(0x3000) == 0x1F180000, "FSAVE (An) after an idle FRESTORE (d16,PC): %08x, expected an IDLE frame",
          rd32(0x3000));

    /* A 68882 (the TT's): FSAVE -(An) and (An)+ its 60-byte IDLE frame,
     * FRESTORE (An)+ past it and past its BUSY frame
     */
    m68k_set_fpu(2);
    const unsigned short f882_code[] = {
        0xF320,                     /* fsave -(a0) */
        0xF359,                     /* frestore (a1)+: the IDLE frame just saved */
        0xF35A,                     /* frestore (a2)+: a BUSY frame */
        0xF31B,                     /* fsave (a3)+ */
        0x4E72, 0x2700,             /* stop #$2700 */
    };
    load(f882_code, 6);
    wr32(0x02C, 0x0B00);
    wr16(0x0B00, 0x4E72);
    wr16(0x0B02, 0x2700);
    wr32(0x4000, 0x1FD40000);       /* a 68882 BUSY frame's first long */
    m68k_set_reg(M68K_REG_A0, 0x3100);
    m68k_set_reg(M68K_REG_A1, 0x3100 - 60);
    m68k_set_reg(M68K_REG_A2, 0x4000);
    m68k_set_reg(M68K_REG_A3, 0x5000);
    m68k_execute(1000);
    CHECK(reg(M68K_REG_PC) != 0xB04, "68882: FSAVE/FRESTORE took the line 1111 exception");
    CHECK(reg(M68K_REG_A0) == 0x3100 - 60, "68882: FSAVE -(An) moved An to %06x, expected %06x",
          reg(M68K_REG_A0), 0x3100 - 60);
    CHECK(rd32(0x3100 - 60) == 0x1F380000, "68882: FSAVE -(An)'s frame %08x, expected a 68882 IDLE frame",
          rd32(0x3100 - 60));
    CHECK(rd32(0x3100 - 4) == 0x70000000, "68882: the IDLE frame's last long %08x", rd32(0x3100 - 4));
    CHECK(reg(M68K_REG_A1) == 0x3100, "68882: FRESTORE (An)+ past the IDLE frame to %06x", reg(M68K_REG_A1));
    CHECK(reg(M68K_REG_A2) == 0x4000 + 216, "68882: FRESTORE (An)+ past the BUSY frame to %06x",
          reg(M68K_REG_A2));
    CHECK(reg(M68K_REG_A3) == 0x5000 + 60 && rd32(0x5000) == 0x1F380000 && rd32(0x5000 + 56) == 0x70000000,
          "68882: FSAVE (An)+ to %06x, frame %08x", reg(M68K_REG_A3), rd32(0x5000));
    m68k_set_fpu(1);
}

/* FMOVEM (2026-12-17): the control registers and FP0-FP7 to and from
 * memory, the address worked out once and the registers in memory in their
 * own order whatever the mode (FPCR, FPSR, FPIAR; FP0 lowest). The control
 * registers with (d16,An) read a displacement word each before, ran on
 * from the wrong place and stored FPSR elsewhere (FreeMiNT 1.19's context
 * save on the Atari TT); -(An) and (An)+ swapped FPCR and FPIAR; FMOVEM.X
 * put every register at (An)'s one address, and FP7 lowest
 */
/* The FPU's operands in every addressing mode the 68881/68882 take (each
 * read and write helper had its own few: FMOVE.X FPn,(d8,An,Xn) wrote
 * nothing, InShape's IS_SHADE on the TT) */
/* FINT and FINTRZ round in the extended format, whatever the size: they
   went through a long, so 2e12 came back as 2147483647 (the Mac II's
   Calculator showed .02147483647 for every result) and -0.4 as +0 */
static void test_fint(void)
{
    static const struct {
        double in;
        int rz, fpcr;
        double out;
    } t[] = {
        { 2e12, 0, 0, 2e12 },
        { 2.5, 0, 0, 2.0 },                         /* to nearest, even */
        { -2.5, 0, 0, -2.0 },
        { -2.7, 1, 0, -2.0 },                       /* FINTRZ */
        { 3000000000000000.5, 1, 0, 3e15 },
        { 1e300, 0, 0, 1e300 },
        { -0.4, 0, 0, -0.0 },                       /* the sign kept */
        { 2.5, 0, 0x20, 2.0 },                      /* FPCR: towards minus infinity */
        { -2.5, 0, 0x20, -3.0 },
        { 2.5, 0, 0x30, 3.0 },                      /* towards plus infinity */
        { -2.7, 1, 0x30, -2.0 },                    /* FINTRZ whatever the mode */
    };
    enum { N = sizeof(t) / sizeof(t[0]) };
    m68k_set_fpu(2);
    unsigned short code[200];
    int n = 0, fpcr = 0;
    for (int i = 0; i < N; i++) {
        if (t[i].fpcr != fpcr) {
            fpcr = t[i].fpcr;
            code[n++] = 0xF23C; code[n++] = 0x9000; code[n++] = 0; code[n++] = (unsigned short)fpcr; /* fmove.l #,fpcr */
        }
        code[n++] = 0xF238; code[n++] = 0x5400; code[n++] = (unsigned short)(0x2000 + 8 * i);  /* fmove.d (in).w,fp0 */
        code[n++] = 0xF200; code[n++] = t[i].rz ? 0x0083 : 0x0081;                             /* fint(rz) fp0,fp1 */
        code[n++] = 0xF238; code[n++] = 0x7480; code[n++] = (unsigned short)(0x2100 + 8 * i);  /* fmove.d fp1,(out).w */
    }
    code[n++] = 0xF23C; code[n++] = 0x9000; code[n++] = 0; code[n++] = 0;
    code[n++] = 0x7E2A;                                           /* moveq #42,d7 */
    code[n++] = 0x4E72; code[n++] = 0x2700;                       /* stop #$2700 */
    load(code, n);
    wr32(0x02C, 0x0B00);                            /* line 1111: stop there */
    wr16(0x0B00, 0x4E72);
    wr16(0x0B02, 0x2700);
    for (int i = 0; i < N; i++) {
        unsigned long long b;
        memcpy(&b, &t[i].in, 8);
        wr32(0x2000 + 8 * i, (unsigned int)(b >> 32));
        wr32(0x2004 + 8 * i, (unsigned int)b);
    }
    m68k_execute(20000);
    CHECK(reg(M68K_REG_D7) == 42, "the FINT program didn't run to its end (PC %x)", reg(M68K_REG_PC));
    for (int i = 0; i < N; i++) {
        unsigned long long want, got = (unsigned long long)rd32(0x2100 + 8 * i) << 32 | rd32(0x2104 + 8 * i);
        double g;
        memcpy(&want, &t[i].out, 8);
        memcpy(&g, &got, 8);
        CHECK(got == want, "%s of %.17g (FPCR %02x): %.17g, expected %.17g", t[i].rz ? "FINTRZ" : "FINT", t[i].in,
              t[i].fpcr, g, t[i].out);
    }
    m68k_set_fpu(1);
}

static void test_fpu_operand_modes(void)
{
    m68k_set_fpu(2);
    unsigned short code[200];
    int n = 0;
    code[n++] = 0xF23C; code[n++] = 0x4000; code[n++] = 0; code[n++] = 3;   /* fmove.l #3,fp0 */
    code[n++] = 0xF230; code[n++] = 0x6800; code[n++] = 0x1004;   /* fmove.x fp0,(4,a0,d1.w) */
    code[n++] = 0xF230; code[n++] = 0x4880; code[n++] = 0x1004;   /* fmove.x (4,a0,d1.w),fp1 */
    code[n++] = 0xF202; code[n++] = 0x6080;                       /* fmove.l fp1,d2 */
    code[n++] = 0xF238; code[n++] = 0x7400; code[n++] = 0x2000;   /* fmove.d fp0,($2000).w */
    code[n++] = 0xF238; code[n++] = 0x5680; code[n++] = 0x2000;   /* fmove.d ($2000).w,fp5 */
    code[n++] = 0xF200; code[n++] = 0x6280;                       /* fmove.l fp5,d0 */
    code[n++] = 0xF203; code[n++] = 0x7800;                       /* fmove.b fp0,d3 */
    code[n++] = 0xF204; code[n++] = 0x7000;                       /* fmove.w fp0,d4 */
    code[n++] = 0xF227; code[n++] = 0x7800;                       /* fmove.b fp0,-(a7) */
    code[n++] = 0xF22A; code[n++] = 0x6C02; code[n++] = 0x0008;   /* fmove.p fp0,(8,a2){#2} */
    code[n++] = 0xF22A; code[n++] = 0x4D80; code[n++] = 0x0008;   /* fmove.p (8,a2),fp3 */
    code[n++] = 0xF205; code[n++] = 0x6180;                       /* fmove.l fp3,d5 */
    code[n++] = 0xF253; code[n++] = 0x000F;                       /* fst (a3) */
    code[n++] = 0xF23C; code[n++] = 0x4A00;                       /* fmove.x #3.0,fp4 */
    code[n++] = 0x4000; code[n++] = 0; code[n++] = 0xC000; code[n++] = 0; code[n++] = 0; code[n++] = 0;
    code[n++] = 0xF206; code[n++] = 0x6200;                       /* fmove.l fp4,d6 */
    code[n++] = 0xF238; code[n++] = 0x4300; code[n++] = 0x8000;   /* fmove.l ($8000).w,fp6: $FFFF8000 */
    code[n++] = 0xF201; code[n++] = 0x6300;                       /* fmove.l fp6,d1 */
    code[n++] = 0x7E2A;                                           /* moveq #42,d7 */
    code[n++] = 0x4E72; code[n++] = 0x2700;                       /* stop #$2700 */
    load(code, n);
    wr32(0x02C, 0x0B00);                            /* line 1111: stop there */
    wr16(0x0B00, 0x4E72);
    wr16(0x0B02, 0x2700);
    wr32(0x8000, 7);                                /* what abs.W $8000 read as $00008000 */
    m68k_set_reg(M68K_REG_A0, 0x3000);
    m68k_set_reg(M68K_REG_D1, 0x10);
    m68k_set_reg(M68K_REG_A2, 0x3400);
    m68k_set_reg(M68K_REG_A3, 0x3500);
    m68k_set_reg(M68K_REG_D3, 0x12345600);
    m68k_set_reg(M68K_REG_D4, 0xABCD0000);
    m68k_execute(20000);
    CHECK(reg(M68K_REG_PC) != 0xB04 && reg(M68K_REG_D7) == 42, "the FPU operands' program didn't run to its end (PC %x)",
          reg(M68K_REG_PC));
    CHECK(rd16(0x3014) == 0x4000 && rd32(0x3018) == 0xC0000000,
          "FMOVE.X to (d8,An,Xn): %04x %08x at $3014, expected 3.0 (4000 C0000000)", rd16(0x3014), rd32(0x3018));
    CHECK(reg(M68K_REG_D2) == 3, "FMOVE.X from (d8,An,Xn): %d, expected 3", reg(M68K_REG_D2));
    CHECK(rd32(0x2000) == 0x40080000 && rd32(0x2004) == 0, "FMOVE.D to abs.W: %08x %08x, expected 3.0 (40080000 0)",
          rd32(0x2000), rd32(0x2004));
    CHECK(reg(M68K_REG_D0) == 3, "FMOVE.D from abs.W: %d, expected 3", reg(M68K_REG_D0));
    CHECK(reg(M68K_REG_D3) == 0x12345603, "FMOVE.B to Dn: %08x, expected its low byte alone (12345603)",
          reg(M68K_REG_D3));
    CHECK(reg(M68K_REG_D4) == 0xABCD0003, "FMOVE.W to Dn: %08x, expected its low word alone (ABCD0003)",
          reg(M68K_REG_D4));
    CHECK(reg(M68K_REG_A7) == 0x8000 - 2 && ram[0x8000 - 2] == 3,
          "FMOVE.B to -(A7): A7 %x, byte %d; expected A7 down by 2 and 3", reg(M68K_REG_A7), ram[0x8000 - 2]);
    CHECK((rd32(0x3408) & 0xF) == 3 && reg(M68K_REG_D5) == 3,
          "FMOVE.P to and from (d16,An): %08x %08x %08x, back %d", rd32(0x3408), rd32(0x340C), rd32(0x3410),
          reg(M68K_REG_D5));
    CHECK(ram[0x3500] == 0xFF, "FST (An): %02x, expected FF", ram[0x3500]);
    CHECK(reg(M68K_REG_D6) == 3, "FMOVE.X #imm: %d, expected 3", reg(M68K_REG_D6));
    CHECK(reg(M68K_REG_D1) == 0, "FMOVE.L from abs.W $8000: %d, read $00008000 (7), expected $FFFF8000 (0)",
          reg(M68K_REG_D1));
    m68k_set_fpu(1);
}

static void test_fmovem(void)
{
    m68k_set_fpu(2);
    unsigned short code[200];
    int n = 0;
    code[n++] = 0xF23C; code[n++] = 0x9C00;         /* fmovem.l #..,#..,#..,fpcr/fpsr/fpiar */
    code[n++] = 0x0000; code[n++] = 0x0010;         /*   FPCR: round to zero */
    code[n++] = 0x0F00; code[n++] = 0x0000;         /*   FPSR */
    code[n++] = 0x1234; code[n++] = 0x5678;         /*   FPIAR */
    code[n++] = 0xF228; code[n++] = 0xBC00; code[n++] = 0x0100;    /* fmovem.l fpcr/fpsr/fpiar,$100(a0) */
    code[n++] = 0x7E01;                             /* moveq #1,d7: run after it */
    code[n++] = 0xF221; code[n++] = 0xBC00;         /* fmovem.l fpcr/fpsr/fpiar,-(a1) */
    code[n++] = 0xF23C; code[n++] = 0x9C00;         /* fmovem.l #0,#0,#0,fpcr/fpsr/fpiar */
    for (int i = 0; i < 6; i++)
        code[n++] = 0;
    code[n++] = 0xF219; code[n++] = 0x9C00;         /* fmovem.l (a1)+,fpcr/fpsr/fpiar */
    code[n++] = 0xF212; code[n++] = 0xBC00;         /* fmovem.l fpcr/fpsr/fpiar,(a2) */
    for (int r = 0; r < 8; r++) {                   /* fmove.l #r+1,fpr */
        code[n++] = 0xF23C; code[n++] = (unsigned short)(0x4000 | r << 7);
        code[n++] = 0; code[n++] = (unsigned short)(r + 1);
    }
    code[n++] = 0xF213; code[n++] = 0xF0FF;         /* fmovem.x fp0-fp7,(a3) */
    code[n++] = 0xF224; code[n++] = 0xE005;         /* fmovem.x fp0/fp2,-(a4) */
    code[n++] = 0xF215; code[n++] = 0xF850;         /* fmovem.x d5,(a5): the list FP1 */
    for (int r = 0; r < 8; r++) {                   /* fmove.l #0,fpr */
        code[n++] = 0xF23C; code[n++] = (unsigned short)(0x4000 | r << 7);
        code[n++] = 0; code[n++] = 0;
    }
    code[n++] = 0xF21B; code[n++] = 0xD0FF;         /* fmovem.x (a3)+,fp0-fp7 */
    code[n++] = 0xF200; code[n++] = 0x6380;         /* fmove.l fp7,d0 */
    code[n++] = 0xF201; code[n++] = 0x6080;         /* fmove.l fp1,d1 */
    code[n++] = 0x7C2A;                             /* moveq #42,d6 */
    code[n++] = 0x4E72; code[n++] = 0x2700;         /* stop #$2700 */
    load(code, n);
    wr32(0x02C, 0x0B00);                            /* line 1111: stop there */
    wr16(0x0B00, 0x4E72);
    wr16(0x0B02, 0x2700);
    m68k_set_reg(M68K_REG_A0, 0x3000);
    m68k_set_reg(M68K_REG_A1, 0x3200);
    m68k_set_reg(M68K_REG_A2, 0x3300);
    m68k_set_reg(M68K_REG_A3, 0x4000);
    m68k_set_reg(M68K_REG_A4, 0x5000);
    m68k_set_reg(M68K_REG_A5, 0x6000);
    m68k_set_reg(M68K_REG_D5, 0x40);
    m68k_execute(20000);
    CHECK(reg(M68K_REG_PC) != 0xB04, "FMOVEM took the line 1111 exception");
    CHECK(reg(M68K_REG_D7) == 1 && reg(M68K_REG_D6) == 42, "FMOVEM: the instructions after it ran wrong (D7 %x, D6 %x)",
          reg(M68K_REG_D7), reg(M68K_REG_D6));
    CHECK(rd32(0x3100) == 0x10 && rd32(0x3104) == 0x0F000000 && rd32(0x3108) == 0x12345678,
          "FMOVEM.L to (d16,An): %08x %08x %08x, expected FPCR FPSR FPIAR in order", rd32(0x3100), rd32(0x3104),
          rd32(0x3108));
    CHECK(rd32(0x3200 - 12) == 0x10 && rd32(0x3200 - 8) == 0x0F000000 && rd32(0x3200 - 4) == 0x12345678,
          "FMOVEM.L to -(An): %08x %08x %08x, expected FPCR FPSR FPIAR upwards", rd32(0x3200 - 12),
          rd32(0x3200 - 8), rd32(0x3200 - 4));
    CHECK(reg(M68K_REG_A1) == 0x3200, "FMOVEM.L -(An) then (An)+: A1 %06x, expected 003200", reg(M68K_REG_A1));
    CHECK(rd32(0x3300) == 0x10 && rd32(0x3304) == 0x0F000000 && rd32(0x3308) == 0x12345678,
          "FMOVEM.L (An)+ back: %08x %08x %08x", rd32(0x3300), rd32(0x3304), rd32(0x3308));
    int fp_ok = 1;
    for (int r = 0; r < 8; r++) {                   /* r + 1 as an extended value */
        unsigned int v = r + 1, e = 0x3FFF;
        while (!(v & 0x80000000)) {
            v <<= 1;
            e--;
        }
        e += 31;
        fp_ok &= rd16(0x4000 + 12 * r) == e && rd32(0x4000 + 12 * r + 4) == v && rd32(0x4000 + 12 * r + 8) == 0;
    }
    CHECK(fp_ok, "FMOVEM.X to (An): FP0-FP7 not in order from (An) up (%04x %08x, %04x %08x)", rd16(0x4000),
          rd32(0x4004), rd16(0x400C), rd32(0x4010));
    CHECK(reg(M68K_REG_A4) == 0x5000 - 24 && rd32(0x5000 - 24 + 4) == 0x80000000 && rd16(0x5000 - 24) == 0x3FFF &&
              rd16(0x5000 - 12) == 0x4000 && rd32(0x5000 - 12 + 4) == 0xC0000000,
          "FMOVEM.X fp0/fp2 to -(An): A4 %06x, %04x %08x, %04x %08x", reg(M68K_REG_A4), rd16(0x5000 - 24),
          rd32(0x5000 - 20), rd16(0x5000 - 12), rd32(0x5000 - 8));
    CHECK(rd16(0x6000) == 0x4000 && rd32(0x6004) == 0x80000000,
          "FMOVEM.X a dynamic list (FP1) to (An): %04x %08x", rd16(0x6000), rd32(0x6004));
    CHECK(reg(M68K_REG_A3) == 0x4000 + 96 && reg(M68K_REG_D0) == 8 && reg(M68K_REG_D1) == 2,
          "FMOVEM.X (An)+ back: A3 %06x, FP7 %d, FP1 %d", reg(M68K_REG_A3), reg(M68K_REG_D0), reg(M68K_REG_D1));
    m68k_set_fpu(1);
}
#endif

static void test_line_f_move16(void)
{
    for (unsigned int op = 0xF620; op <= 0xF627; op++) {
        const unsigned short code[] = { op, 0x588F, 0x4E71 };
        load(code, 3);
        wr32(0x02C, 0x0B00);        /* line 1111 */
        wr16(0x0B00, 0x4E72);       /* STOP #$2700 */
        wr16(0x0B02, 0x2700);
        m68k_set_reg(M68K_REG_A0, 0x2000);
        m68k_set_reg(M68K_REG_A5, 0x3000);
        wr32(0x2000, 0x12345678);
        m68k_execute(1000);
        unsigned int sp = reg(M68K_REG_SP);
        CHECK(reg(M68K_REG_PC) == 0xB04, "$%04x: PC %06x, expected the line 1111 handler", op, reg(M68K_REG_PC));
        CHECK(rd32(sp + 2) == 0x1000, "$%04x: stacked PC %06x, expected the opcode's", op, rd32(sp + 2));
        CHECK(reg(M68K_REG_A0) == 0x2000 && reg(M68K_REG_A5) == 0x3000 && rd32(0x3000) == 0,
              "$%04x: ran as a MOVE16", op);
    }
}

#if defined(M68K_68020) || defined(M68K_68030)
/* A coprocessor other than the MMU and the FPU takes line 1111: a
 * 68040's CINVA ($F418, FreeMiNT's test for a 68040), CPUSHA ($F4F8),
 * cpScc, cpDBcc, cpTRAPcc, cpBcc with IDs 2-7 (they ran as nothing until
 * 2026-12-17: FreeMiNT on the TT took its 68030 for a 68040) */
static void test_line_f_coprocessors(void)
{
    static const unsigned short ops[] = { 0xF418, 0xF4F8, 0xF440, 0xF648, 0xF87A, 0xFA80, 0xFCC0, 0xF500 };
    for (unsigned int i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        const unsigned short code[] = { ops[i], 0x0000, 0x0000, 0x4E71 };
        load(code, 4);
        wr32(0x02C, 0x0B00);        /* line 1111 */
        wr16(0x0B00, 0x4E72);       /* STOP #$2700 */
        wr16(0x0B02, 0x2700);
        m68k_execute(1000);
        CHECK(reg(M68K_REG_PC) == 0xB04, "$%04x: PC %06x, expected the line 1111 handler", ops[i], reg(M68K_REG_PC));
        CHECK(rd32(reg(M68K_REG_SP) + 2) == 0x1000, "$%04x: stacked PC %06x, expected the opcode's", ops[i],
              rd32(reg(M68K_REG_SP) + 2));
    }
}

/* CACR keeps the CPU's own bits: a 68030's 0-4 and 8-13 (bit 15, the
 * 68040's instruction cache, stuck before: the LC III's ROM took it for a
 * 68040), a 68020's 0-3 */
static void test_cacr_bits(void)
{
    const unsigned short code[] = { 0x70FF, 0x4E7B, 0x0002, 0x4E7A, 0x1002, 0x4E72, 0x2700 };  /* moveq #-1,d0; movec d0,cacr; movec cacr,d1 */
    load(code, 7);
    m68k_execute(1000);
#ifdef M68K_68030
    CHECK(reg(M68K_REG_D1) == 0x3F1F, "68030: CACR read back %08x, expected 00003f1f", reg(M68K_REG_D1));
#else
    CHECK(reg(M68K_REG_D1) == 0x000F, "68020: CACR read back %08x, expected 0000000f", reg(M68K_REG_D1));
#endif
}

/* Without m68k_set_fpu() an FPU instruction takes line 1111 (a 68030
 * alone: a Falcon's; it ran as an FPU's before 2026-12-17); with it, it runs */
static void test_fpu_absent(void)
{
    const unsigned short code[] = { 0xF200, 0x00A2, 0x4E71, 0x4E72, 0x2700 };   /* fadd.x fp0,fp1; nop; stop */
    m68k_set_fpu(0);
    load(code, 5);
    wr32(0x02C, 0x0B00);            /* line 1111 */
    wr16(0x0B00, 0x4E72);           /* STOP #$2700 */
    wr16(0x0B02, 0x2700);
    m68k_execute(1000);
    CHECK(reg(M68K_REG_PC) == 0xB04, "no FPU: PC %06x, expected the line 1111 handler", reg(M68K_REG_PC));
    CHECK(rd32(reg(M68K_REG_SP) + 2) == 0x1000, "no FPU: stacked PC %06x, expected the FADD's",
          rd32(reg(M68K_REG_SP) + 2));
    m68k_set_fpu(2);
    load(code, 5);
    m68k_execute(1000);
    CHECK(reg(M68K_REG_PC) == 0x100A, "a 68882: PC %06x, expected past the FADD and the NOP's STOP", reg(M68K_REG_PC));
}
#endif

static void test_address_error(void)
{
    const unsigned short code[] = { 0x3039, 0x0000, 0x1001, 0x4E71 };  /* MOVE.W $1001.L,D0 */
    load(code, 4);
    m68k_execute(1000);

    unsigned int sp = reg(M68K_REG_SP);
    CHECK(reg(M68K_REG_PC) == 0x704, "address error: PC %06x, expected handler", reg(M68K_REG_PC));
    CHECK(rd32(sp + 2) == 0x1001, "address error: access address %08x", rd32(sp + 2));

    const unsigned short jmp[] = { 0x4EF9, 0x0000, 0x1001 };            /* JMP $1001.L */
    load(jmp, 3);
    m68k_execute(1000);
    CHECK(reg(M68K_REG_PC) == 0x704, "odd opcode fetch: PC %06x, expected handler", reg(M68K_REG_PC));
}

static void test_interrupts(void)
{
    const unsigned short code[] = { 0x46FC, 0x2300, 0x60FE };           /* MOVE #$2300,SR; BRA.S * */

    load(code, 3);
    ack_vector = 64;
    m68k_set_irq(6);
    m68k_execute(1000);
    CHECK(last_ack_level == 6, "vectored: ack level %u", last_ack_level);
    CHECK(reg(M68K_REG_PC) == 0x904, "vectored: PC %06x, expected vector 64 handler", reg(M68K_REG_PC));

    load(code, 3);
    ack_vector = M68K_INT_ACK_AUTOVECTOR;
    m68k_set_irq(4);
    m68k_execute(1000);
    CHECK(reg(M68K_REG_PC) == 0xA04, "autovector: PC %06x, expected level 4 handler", reg(M68K_REG_PC));
}

/* An interrupt takes the same time whatever vector the device gives (the
 * 68000's 44 cycles): the exception table had 4 for the user vectors, the
 * ST's MFP's. MOVE to SR lowers the mask and takes it within the instruction
 */
static void test_interrupt_cycles(void)
{
    const unsigned short code[] = { 0x46FC, 0x2300, 0x60FE };           /* MOVE #$2300,SR; BRA.S * */
    int used[2];
    for (int v = 0; v < 2; v++) {
        load(code, 3);
        ack_vector = v ? 64 : M68K_INT_ACK_AUTOVECTOR;
        m68k_set_irq(6);
        used[v] = m68k_execute(1);
    }
    CHECK(used[1] == used[0] && used[0] > 44, "interrupt: %d cycles autovectored, %d vectored", used[0], used[1]);
}

/* M68K_BUS_SLOTS (the ST): every instruction whole 4-cycle slots. MOVEQ 4,
 * DBRA 10 -> 12 (14 -> 16 as it ends), EXG 6 -> 8; the write that ends the
 * slice 20
 */
static void test_bus_slots(void)
{
    unsigned short code[20];
    int n = 0;
    code[n++] = 0x7009;                                 /* MOVEQ #9,D0 */
    code[n++] = 0x51C8; code[n++] = 0xFFFE;             /* DBRA D0,* */
    for (int i = 0; i < 10; i++) code[n++] = 0xC141;    /* EXG D0,D1 */
    code[n++] = 0x33FC; code[n++] = 0x1234;             /* MOVE.W #$1234,$F00000.L */
    code[n++] = 0x00F0; code[n++] = 0x0000;
    load(code, n);
    int used = m68k_execute(100000);
#ifdef M68K_BUS_SLOTS
    int want = 4 + 9 * 12 + 16 + 10 * 8 + 20;
#else
    int want = 4 + 9 * 10 + 14 + 10 * 6 + 20;
#endif
    CHECK(used == want, "bus slots: %d cycles, expected %d", used, want);
}

/* M68K_BUS_SLOTS: pairing. An instruction ending with an odd 2-cycle
 * internal step and one starting with one share a slot (Hatari's, esp32ste's
 * tools/cpuprobe.py KIND=pairs): EXG + a taken BRA 16, not 8 + 12. Each case
 * then MOVE.W #$1234,$F00000.L (20), which ends the slice. Without bus
 * slots the bare sums
 */
static void test_bus_pairing(void)
{
    static const struct {
        const char *what;
        unsigned short code[3];
        int words, slots, bare;
    } cases[] = {
        { "exg + bra.w (taken)", { 0xC141, 0x6000, 0x0002 }, 3, 16, 16 },
        { "cmp.l + bne.s (not taken) + nop", { 0xB280, 0x6602, 0x4E71 }, 3, 20, 18 },
        { "lsl.w #8 + move.w 0(a0,d0.w),d1", { 0xE149, 0x3230, 0x0000 }, 3, 36, 36 },
        { "add.l d0,d1 (8) + bra.w", { 0xD280, 0x6000, 0x0002 }, 3, 20, 18 },
#ifdef M68K_BUS_SLOTS
        { "bset d0,d1 (bit 0: 6) + bra.w", { 0x01C1, 0x6000, 0x0002 }, 3, 16, 16 },
#else
        { "bset d0,d1 (8 whatever the bit) + bra.w", { 0x01C1, 0x6000, 0x0002 }, 3, 18, 18 },
#endif
    };
    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned short code[8];
        int n = 0;
        for (int w = 0; w < cases[i].words; w++) code[n++] = cases[i].code[w];
        code[n++] = 0x33FC; code[n++] = 0x1234;         /* MOVE.W #$1234,$F00000.L */
        code[n++] = 0x00F0; code[n++] = 0x0000;
        load(code, n);
        m68k_set_reg(M68K_REG_D0, 0);
        m68k_set_reg(M68K_REG_D1, 0);
        m68k_set_reg(M68K_REG_A0, 0x2000);
        int used = m68k_execute(100000) - 20;
#ifdef M68K_BUS_SLOTS
        int want = cases[i].slots;
#else
        int want = cases[i].bare;
#endif
        CHECK(used == want, "%s: %d cycles, expected %d", cases[i].what, used, want);
    }
}

/* M68K_DIVIDE_TIMING (the ST): DIVU and DIVS take their real time, else the
 * table's 140 and 158. Rounded to the ST's 4-cycle slots these are what
 * Hatari's cycle-exact 68000 takes (esp32ste's tools/cpuprobe.py: 136,
 * 120, 152, 140, 16)
 */
static void test_divide_time(void)
{
    static const struct { unsigned int dividend, divisor; int s, real; } cases[] = {
        { 0, 0xFFFF, 0, 136 }, { 100000, 7, 0, 118 },
        { 0, 0xFFFF, 1, 152 }, { 0xFFFE7960, 7, 1, 138 }, { 100000, 1, 1, 16 },     /* -100000; overflow */
    };
    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const unsigned short code[] = {
            0x223C, cases[i].dividend >> 16, cases[i].dividend & 0xFFFF,  /* MOVE.L #dividend,D1 */
            0x263C, cases[i].divisor >> 16, cases[i].divisor & 0xFFFF,    /* MOVE.L #divisor,D3 */
            cases[i].s ? 0x83C3 : 0x82C3,                                  /* DIVS/DIVU D3,D1 */
            0x33FC, 0x1234, 0x00F0, 0x0000,                                /* MOVE.W #$1234,$F00000.L */
        };
        load(code, 11);
        int used = m68k_execute(100000);
#ifdef M68K_DIVIDE_TIMING
        int t = cases[i].real;
#else
        int t = cases[i].s ? 158 : 140;
#endif
#ifdef M68K_BUS_SLOTS
        t = (t + 3) & ~3;
#endif
        CHECK(used == 12 + 12 + t + 20, "%s $%x / $%x: %d cycles, expected %d", cases[i].s ? "divs" : "divu",
              cases[i].dividend, cases[i].divisor, used - 12 - 12 - 20, t);
    }
}

static void test_disassembler(void)
{
    const unsigned short code[] = { 0x3039, 0x00FF, 0x8000 };
    char buf[100];
    load(code, 3);
    m68k_disassemble(buf, 0x1000, M68K_CPU_TYPE_68000);
    CHECK(strstr(buf, "move.w") != NULL, "disassembly '%s'", buf);
}

static void test_self_modifying_code(void)
{
    /* Change the following MOVEQ. The 68000 has fetched its old word
     * before the write; a taken branch must then fetch the changed word. */
    const unsigned short code[] = {
        0x3081,                 /* MOVE.W D1,(A0) */
        0x7001,                 /* MOVEQ #1,D0 (changed to #2) */
        0x4EF9, 0x0000, 0x1002 /* JMP $1002.L */
    };
    load(code, sizeof(code) / sizeof(code[0]));
    m68k_set_reg(M68K_REG_A0, 0x1002);
    m68k_set_reg(M68K_REG_D1, 0x7002);
    m68k_execute(8);             /* MOVE.W */
    CHECK(rd16(0x1002) == 0x7002, "next opcode was not written");
    m68k_execute(4);             /* MOVEQ */
#ifdef M68K_PREFETCH
    CHECK(reg(M68K_REG_D0) == 1, "prefetched opcode: D0 %u", reg(M68K_REG_D0));
#else
    CHECK(reg(M68K_REG_D0) == 2, "uncached opcode: D0 %u", reg(M68K_REG_D0));
#endif
    m68k_execute(10);            /* JMP */
    m68k_execute(4);             /* changed MOVEQ */
    CHECK(reg(M68K_REG_D0) == 2, "branch used stale opcode: D0 %u", reg(M68K_REG_D0));

    /* An extension word also prefetches the following opcode. */
    const unsigned short immediate[] = { 0x30BC, 0x7002, 0x7001, 0x4E72, 0x2700 };
    load(immediate, sizeof(immediate) / sizeof(immediate[0]));
    m68k_set_reg(M68K_REG_A0, 0x1004);
    m68k_execute(12);            /* MOVE.W #$7002,(A0) */
    m68k_execute(4);             /* MOVEQ */
#ifdef M68K_PREFETCH
    CHECK(reg(M68K_REG_D0) == 1, "extension prefetch: D0 %u", reg(M68K_REG_D0));
#else
    CHECK(reg(M68K_REG_D0) == 2, "extension without prefetch: D0 %u", reg(M68K_REG_D0));
#endif

    /* The 68000 queues two words: an instruction begins with the next
     * one's second word fetched too. A read-modify-write fetches the word
     * after that before it writes (Toki's boot code: ADD.L over the next
     * DBcc's displacement); a MOVE writes first, but to -(An) after. */
    static const struct {
        unsigned short op;              /* writes ADDI's immediate with D1 = 5 */
        unsigned int a0, cycles;
        unsigned int old;               /* 1 when the old immediate runs */
        const char *what;
    } second[] = {
        { 0xD350, 0x1004, 12, 1, "ADD.W D1,(A0)" },
        { 0x3081, 0x1004, 8, 0, "MOVE.W D1,(A0)" },
        { 0x3101, 0x1006, 8, 1, "MOVE.W D1,-(A0)" },
    };
    for (unsigned i = 0; i < sizeof(second) / sizeof(second[0]); i++) {
        const unsigned short addi[] = { second[i].op, 0x0640, 0x0001, 0x4E72, 0x2700 };
        load(addi, sizeof(addi) / sizeof(addi[0]));
        m68k_set_reg(M68K_REG_A0, second[i].a0);
        m68k_set_reg(M68K_REG_D0, 0);
        m68k_set_reg(M68K_REG_D1, second[i].op == 0xD350 ? 4 : 5);
        m68k_execute(second[i].cycles);
        CHECK(rd16(0x1004) == 5, "%s: the immediate %04x", second[i].what, rd16(0x1004));
        m68k_execute(8);             /* ADDI.W #?,D0 */
#ifdef M68K_PREFETCH
        unsigned int want = second[i].old ? 1 : 5;
#else
        unsigned int want = 5;
#endif
        CHECK(reg(M68K_REG_D0) == want, "%s then ADDI: D0 %u, expected %u", second[i].what,
              reg(M68K_REG_D0), want);
    }
}

/* Trace: an instruction is traced when T1 was set as it began (or, on the
 * 68020, T0 and it changed the flow). m68k_execute()'s quick loop runs
 * while neither bit is set as a slice starts: an SR write that sets one
 * (MOVE to SR, RTE) must hand over before the next instruction. The
 * handler at $800 stores each traced instruction's next PC at (A0)+.
 * Run as one slice and as slices of an instruction or two.
 */
static void trace_run(const unsigned short *code, int words, int slice, const unsigned int *want, int n,
                      const char *what)
{
    load(code, words);
    wr32(0x024, 0x0800);                    /* trace vector */
    wr16(0x800, 0x20EF);                    /* MOVE.L 2(A7),(A0)+ */
    wr16(0x802, 0x0002);
    wr16(0x804, 0x4E73);                    /* RTE */
    m68k_set_reg(M68K_REG_A0, 0x500);
    for (int i = 0; i < 400 && !(reg(M68K_REG_PC) >= 0x1000 && rd16(reg(M68K_REG_PC) - 4) == 0x4E72); i++) {
        m68k_execute(slice);
    }
    int got = (reg(M68K_REG_A0) - 0x500) / 4;
    CHECK(got == n, "%s, slices of %d: %d traces, expected %d", what, slice, got, n);
    for (int i = 0; i < got && i < n; i++) {
        CHECK(rd32(0x500 + i * 4) == want[i], "%s, slices of %d: trace %d after %06x, expected %06x",
              what, slice, i, rd32(0x500 + i * 4), want[i]);
    }
}

static void test_trace(int cpu020)
{
    static const unsigned short t1[] = {
        0x46FC, 0xA700,         /* MOVE #$A700,SR: T1 on (not traced) */
        0x7001,                 /* MOVEQ #1,D0: traced */
        0x7202,                 /* MOVEQ #2,D1: traced */
        0x46FC, 0x2700,         /* MOVE #$2700,SR: T1 off (traced: on as it began) */
        0x7403,                 /* MOVEQ #3,D2 */
        0x4E72, 0x2700          /* STOP */
    };
    static const unsigned int t1_want[] = { 0x1006, 0x1008, 0x100C };
    static const unsigned short t0[] = {
        0x46FC, 0x6700,         /* MOVE #$6700,SR: T0 on */
        0x7001,                 /* MOVEQ #1,D0: no change of flow */
        0x6002,                 /* BRA.S $100A: traced */
        0x4E71,
        0x7202,                 /* MOVEQ #2,D1 */
        0x46FC, 0x2700,         /* MOVE #$2700,SR: T0 off */
        0x6000, 0x0002,         /* BRA.W $1014 */
        0x4E72, 0x2700          /* STOP */
    };
    static const unsigned int t0_want[] = { 0x100A, 0x1010 };
    static const int slices[] = { 1, 4, 8, 100000 };
    for (int s = 0; s < 4; s++) {
        trace_run(t1, sizeof(t1) / 2, slices[s], t1_want, 3, "T1");
        if (cpu020) {
            trace_run(t0, sizeof(t0) / 2, slices[s], t0_want, 2, "T0");
        }
    }
}

static int done(void)
{
#ifdef M68K_HOST_LOOP
    CHECK(host_runs > 0 && host_instructions > 0, "the machine's loop ran %d times, %d instructions", host_runs,
          host_instructions);
#endif
    printf(failures ? "%d check(s) failed\n" : "all checks passed\n", failures);
    return failures != 0;
}

int main(void)
{
    m68k_init();
    m68k_set_int_ack_callback(int_ack);
#if defined(M68K_68020) || defined(M68K_68030)
    /* (the 68020's and 68030's own checks: trace with T0, the FPU's frames) */
#ifdef M68K_68030
    m68k_set_cpu_type(M68K_CPU_TYPE_68030);
#else
    m68k_set_cpu_type(M68K_CPU_TYPE_68020);
#endif
    test_trace(1);
    test_line_f_move16();
    test_line_f_coprocessors();
    test_cacr_bits();
    test_fpu_absent();
    test_fpu_save_restore();
    test_fmovem();
    test_fpu_operand_modes();
    test_fint();
#ifdef M68K_68030
    test_movem_pd_writes(1);
#else
    test_movem_pd_writes(0);
#endif
    test_fpu_timing();
#ifdef M68K_FETCH_CALLBACKS
    test_fetch_reads();
#endif
    return done();
#endif
    m68k_set_cpu_type(M68K_CPU_TYPE_68000);
#ifdef M68K_PACKED_TABLE
    /* (every check below through the packed table) */
    static unsigned char tables[0x10000 * sizeof(void *) + 0x10000];
    m68k_use_table_copies(tables);
    CHECK(m68k_packed_dispatch(), "the packed table wasn't built");
#endif

    test_trace(0);
    test_cycles_and_timeslice();
    test_addq_an_cycles();
    test_bus_error();
    test_bus_error_write();
    test_double_fault();
    test_address_error();
    test_line_f_move16();
    test_interrupts();
    test_interrupt_cycles();
    test_bus_slots();
    test_bus_pairing();
    test_divide_time();
    test_disassembler();
    test_self_modifying_code();
    test_movem_pd_writes(0);
    return done();
}
