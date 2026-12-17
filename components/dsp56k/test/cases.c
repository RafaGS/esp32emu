/*
 * DSP56001 core tests that programs alone can't drive (dsp56k.h): the
 * bootstrap ROM through the host interface and from an EPROM, interrupts
 * (fast, long, IRQA edge and level, host commands, SWI, the illegal
 * instruction, priorities), the SCI timer, the SSI's slots (and its frames
 * from the core's clock), the host
 * interface's flags. Instruction words hand-assembled (and checked with
 * a56 where noted).
 */
#include <stdio.h>
#include <string.h>
#include "dsp56k.h"

static int s_fail, s_checks;

#define CHECK(name, got, want) do { \
    long long g_ = (long long)(got), w_ = (long long)(want); \
    s_checks++; \
    if (g_ != w_) { \
        s_fail++; \
        printf("  FAILED: %s: got %llX, want %llX\n", name, g_, w_); \
    } \
} while (0)

static uint32_t s_x[65536], s_y[65536], s_p[65536];
static dsp56k_t s_d;

static void fresh(int mode)
{
    memset(s_x, 0, sizeof(s_x));
    memset(s_y, 0, sizeof(s_y));
    memset(s_p, 0, sizeof(s_p));
    dsp56k_init(&s_d, NULL);
    dsp56k_map(&s_d, DSP56K_X, 0, 65536, s_x);
    dsp56k_map(&s_d, DSP56K_Y, 0, 65536, s_y);
    dsp56k_map(&s_d, DSP56K_P, 0, 65536, s_p);
    dsp56k_set_reset(&s_d, false, mode);
}

static void run_insns(int n)
{
    for (int i = 0; i < n; i++) {
        dsp56k_step(&s_d);
    }
}

static void host_word(uint32_t v)
{
    dsp56k_host_write(&s_d, DSP56K_HOST_RXH, (uint8_t)(v >> 16));
    dsp56k_host_write(&s_d, DSP56K_HOST_RXM, (uint8_t)(v >> 8));
    dsp56k_host_write(&s_d, DSP56K_HOST_RXL, (uint8_t)v);
}

/* The bootstrap ROM: mode 1, P:$C000 bit 23 clear: 3 words through the host
 * interface then HF0, the program at P:$0000 in mode 2 [2.4] */
static void test_boot_host(void)
{
    fresh(1);
    dsp56k_poke(&s_d, DSP56K_P, 0xC000, 0x000000);                             /* bit 23 clear: the host */
    CHECK("boot: mode 1 starts at P:0", s_d.pc, 0);
    int guard = 0;
    while (!(s_d.pbc & 1) && guard++ < 100) {
        dsp56k_step(&s_d);
    }
    CHECK("boot: the host interface enabled (BSET #0,X:$FFE0)", s_d.pbc & 1, 1);
    /* the program: MOVE #$123456,X0 (44F400 123456), then STOP (000087) */
    const uint32_t prog[3] = { 0x44F400, 0x123456, 0x000087 };
    for (int i = 0; i < 3; i++) {
        guard = 0;
        while (!(dsp56k_host_read(&s_d, DSP56K_HOST_ISR) & 2) && guard++ < 100) {
            dsp56k_step(&s_d);                          /* TXDE: the DSP took the last word */
        }
        host_word(prog[i]);
    }
    for (int i = 0; i < 50; i++) {
        dsp56k_step(&s_d);
    }
    dsp56k_host_write(&s_d, DSP56K_HOST_ICR, 0x08);     /* HF0: the end */
    guard = 0;
    while (s_d.wait_state != 2 && guard++ < 200) {
        dsp56k_step(&s_d);
    }
    CHECK("boot: P:0-2 loaded", s_d.pram[0] == 0x44F400 && s_d.pram[1] == 0x123456 && s_d.pram[2] == 0x000087, 1);
    CHECK("boot: mode 2 after (MOVEC #2,OMR)", s_d.omr & 3, 2);
    CHECK("boot: the loaded program ran from P:$0000 (X0)", (uint32_t)s_d.x0 & 0xFFFFFF, 0x123456);
    CHECK("boot: stopped", s_d.wait_state, 2);
}

/* From an EPROM at P:$C000: 512 words of three bytes, low byte first */
static void test_boot_eprom(void)
{
    fresh(1);
    const uint32_t prog[3] = { 0x45F400, 0xABCDEF, 0x000087 };     /* MOVE #$ABCDEF,X1; STOP */
    for (int i = 0; i < 512; i++) {
        uint32_t w = i < 3 ? prog[i] : 0;
        s_p[0xC000 + 3 * i] = (w & 0xFF) | (i == 0 ? 0x800000 : 0);  /* (bit 23 of the first: the EPROM) */
        s_p[0xC001 + 3 * i] = (w >> 8) & 0xFF;
        s_p[0xC002 + 3 * i] = (w >> 16) & 0xFF;
    }
    int guard = 0;
    while (s_d.wait_state != 2 && guard++ < 100000) {
        dsp56k_step(&s_d);
    }
    CHECK("boot EPROM: 512 words from bytes", s_d.pram[0] == 0x45F400 && s_d.pram[1] == 0xABCDEF, 1);
    CHECK("boot EPROM: the program ran", (uint32_t)s_d.x1 & 0xFFFFFF, 0xABCDEF);
}

/* Interrupts [6] */
static void test_interrupts(void)
{
    /* a fast IRQA interrupt: the vector's two words ADD X0,A; NOP, the main
       program a loop of NOPs (JMP <$100: 0C0100) */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x08, 0x200040);                          /* ADD X0,A */
    dsp56k_poke(&s_d, DSP56K_P, 0x09, 0x000000);
    s_d.x0 = 0x010000;
    s_d.ipr = 0x0001;                                   /* IRQA level 0, level-triggered */
    s_d.sr = 0x0000;                                    /* (mask 0) */
    run_insns(3);
    CHECK("IRQA level: nothing while not asserted", s_d.a.v, 0);
    dsp56k_set_irqa(&s_d, true);
    run_insns(1);                                       /* (the vector's two words: one step) */
    CHECK("IRQA fast: the vector's ADD ran", dsp56k_acc(&s_d, 0), 0x00010000000000LL);
    CHECK("IRQA fast: back in the program", s_d.pc >= 0x100 && s_d.pc <= 0x101, 1);
    run_insns(3);
    CHECK("IRQA level: again while asserted", dsp56k_acc(&s_d, 0) >= 0x00020000000000LL, 1);
    dsp56k_set_irqa(&s_d, false);

    /* edge-triggered: once per falling edge */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x08, 0x200040);
    s_d.x0 = 0x010000;
    s_d.ipr = 0x0005;                                   /* IRQA level 0, edge */
    s_d.sr = 0;
    dsp56k_set_irqa(&s_d, true);
    run_insns(20);
    CHECK("IRQA edge: once", dsp56k_acc(&s_d, 0), 0x00010000000000LL);

    /* a long interrupt: JSR in the vector, RTI back; SR's mask raised */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x08, 0x0D0200);                          /* JSR <$200 */
    dsp56k_poke(&s_d, DSP56K_P, 0x200, 0x200040);                              /* ADD X0,A */
    dsp56k_poke(&s_d, DSP56K_P, 0x201, 0x000004);                              /* RTI */
    s_d.x0 = 0x010000;
    s_d.ipr = 0x0006;                                   /* IRQA level 1, edge */
    s_d.sr = 0;
    dsp56k_set_irqa(&s_d, true);
    dsp56k_step(&s_d);                                  /* the vector's JSR */
    CHECK("long interrupt: in the routine", s_d.pc, 0x200);
    CHECK("long interrupt: the mask raised to 2 (IPL 1 + 1)", (s_d.sr >> 8) & 3, 2);
    CHECK("long interrupt: SP 1", s_d.sp, 1);
    run_insns(2);
    CHECK("long interrupt: RTI back, mask restored", s_d.pc == 0x100 || s_d.pc == 0x101, 1);
    CHECK("long interrupt: SR's mask 0 again", (s_d.sr >> 8) & 3, 0);
    CHECK("long interrupt: SP 0", s_d.sp, 0);

    /* masked: IPL 0 with mask 1 */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x08, 0x200040);
    s_d.x0 = 0x010000;
    s_d.ipr = 0x0001;
    s_d.sr = 0x0100;
    dsp56k_set_irqa(&s_d, true);
    run_insns(10);
    CHECK("IRQA masked by I1 I0", s_d.a.v, 0);

    /* SWI: level 3, mask 3 in the routine */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000006);                              /* SWI */
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x000087);
    dsp56k_poke(&s_d, DSP56K_P, 0x06, 0x0D0200);                          /* JSR <$200 */
    dsp56k_poke(&s_d, DSP56K_P, 0x200, 0x000087);                              /* STOP */
    s_d.sr = 0;
    run_insns(3);
    CHECK("SWI: its routine", s_d.pc, 0x201);
    CHECK("SWI: mask 3", (s_d.sr >> 8) & 3, 3);
    CHECK("SWI: the return address stacked", s_d.ssh[1], 0x101);

    /* the illegal instruction */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000005);                              /* ILLEGAL */
    dsp56k_poke(&s_d, DSP56K_P, 0x3E, 0x0D0200);
    dsp56k_poke(&s_d, DSP56K_P, 0x200, 0x000087);
    run_insns(3);
    CHECK("ILLEGAL: the exception at $3E", s_d.pc, 0x201);

    /* a host command: HV 2 x $14 = $28, HCIE */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x28, 0x200040);                          /* ADD X0,A */
    s_d.x0 = 0x010000;
    s_d.pbc = 1;
    s_d.hi.hcr = 0x04;                                  /* HCIE */
    s_d.ipr = 0x0400;                                   /* host level 0 */
    s_d.sr = 0;
    dsp56k_host_write(&s_d, DSP56K_HOST_CVR, 0x80 | 0x14);
    CHECK("host command: HCP set", s_d.hi.hsr & 4, 4);
    run_insns(4);
    CHECK("host command: its vector ran", dsp56k_acc(&s_d, 0), 0x00010000000000LL);
    CHECK("host command: HC cleared", dsp56k_host_read(&s_d, DSP56K_HOST_CVR) & 0x80, 0);

    /* priority: IRQB at level 2 before IRQA at level 0 */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x08, 0x200040);                          /* IRQA: ADD X0,A */
    dsp56k_poke(&s_d, DSP56K_P, 0x0A, 0x200048);                          /* IRQB: ADD X0,B */
    s_d.x0 = 0x010000;
    s_d.ipr = 0x0001 | 0x0018 | 0x0004 | 0x0020;        /* IRQA IPL 0 edge, IRQB IPL 2 edge */
    s_d.sr = 0;
    dsp56k_set_irqa(&s_d, true);
    dsp56k_set_irqb(&s_d, true);
    dsp56k_step(&s_d);                                  /* (the first interrupt's two words) */
    CHECK("priority: IRQB (IPL 2) first", dsp56k_acc(&s_d, 1) != 0 && dsp56k_acc(&s_d, 0) == 0, 1);

    /* the same level: IRQA before IRQB (the order within a level) */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x08, 0x200040);                          /* IRQA: ADD X0,A */
    dsp56k_poke(&s_d, DSP56K_P, 0x0A, 0x200048);                          /* IRQB: ADD X0,B */
    s_d.x0 = 0x010000;
    s_d.ipr = 0x0002 | 0x0010 | 0x0004 | 0x0020;        /* both IPL 1, edge */
    s_d.sr = 0;
    dsp56k_set_irqa(&s_d, true);
    dsp56k_set_irqb(&s_d, true);
    dsp56k_step(&s_d);
    CHECK("priority: the same level, IRQA first", dsp56k_acc(&s_d, 0) != 0 && dsp56k_acc(&s_d, 1) == 0, 1);

    /* the IPR changed by the program between interrupts: its new levels count */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x08F4BF);       /* MOVEP #$000008,X:$FFFF: IRQA off, IRQB IPL 0 level */
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x000008);
    dsp56k_poke(&s_d, DSP56K_P, 0x102, 0x0C0102);       /* JMP $0102 */
    dsp56k_poke(&s_d, DSP56K_P, 0x08, 0x200040);        /* IRQA: ADD X0,A */
    dsp56k_poke(&s_d, DSP56K_P, 0x0A, 0x200048);        /* IRQB: ADD X0,B */
    s_d.x0 = 0x010000;
    s_d.ipr = 0x0001;                                   /* IRQA IPL 0 level, IRQB off */
    s_d.sr = 0;
    dsp56k_set_irqb(&s_d, true);
    dsp56k_step(&s_d);                                  /* (arbitrated under the old IPR: IRQB asks, off) */
    CHECK("IPR: IRQB off under the old one", dsp56k_acc(&s_d, 1), 0);
    dsp56k_set_irqa(&s_d, true);
    run_insns(6);
    CHECK("IPR written: IRQB taken, IRQA no longer", dsp56k_acc(&s_d, 1) != 0 && dsp56k_acc(&s_d, 0) == 0, 1);
}

/* The SCI timer and the SSI [7] */
static void test_peripherals(void)
{
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x1C, 0x200040);                          /* the SCI timer's vector: ADD X0,A */
    s_d.x0 = 0x010000;
    s_d.sr = 0;
    dsp56k_poke(&s_d, DSP56K_P, 0, 0);
    /* through the program's own peripheral writes would need MOVEP; set the
       registers as MOVEP leaves them */
    s_d.ipr = 0xC000;                                   /* SCI level 2 */
    s_d.pcc = 0x0003;                                   /* RXD, TXD: the SCI out of reset */
    s_d.sci.sccr = 0x000F;                              /* CD 15: a period of 64 x 16 = 1024 clocks */
    s_d.sci.scr = 0x2000;                               /* TMIE */
    s_d.next_timer = s_d.clk + 1024;
    s_d.until = s_d.clk + 1024 * 10 + 100;
    dsp56k_run(&s_d);
    CHECK("SCI timer: ten ticks in 10,240 clocks", dsp56k_acc(&s_d, 0), 0x000A0000000000LL);

    /* SSI: a received word in normal mode, RDF, the receive interrupt */
    fresh(0);
    s_d.pcc = 0x1F8;                                    /* the SSI's pins */
    s_d.ssi.crb = 0x3000;                               /* TE, RE */
    s_d.ssi.tx = 0x123456;
    s_d.ssi.sr &= (uint8_t)~0x40;                       /* (TX written: TDE clear) */
    unsigned f;
    uint32_t out = dsp56k_ssi_slot(&s_d, 0xABCDEF, DSP56K_SSI_RX_VALID | DSP56K_SSI_FIRST, &f);
    CHECK("SSI: TX sent", out, 0x123456);
    CHECK("SSI: TX valid", f & DSP56K_SSI_TX_VALID, DSP56K_SSI_TX_VALID);
    CHECK("SSI: RX received, RDF", s_d.ssi.rx == 0xABCDEF && (s_d.ssi.sr & 0x80), 1);
    out = dsp56k_ssi_slot(&s_d, 0x111111, DSP56K_SSI_RX_VALID, &f);
    CHECK("SSI: underrun sends the last word again", out == 0x123456 && (f & DSP56K_SSI_TX_UNDERRUN), 1);
    CHECK("SSI: overrun keeps the old word, ROE", s_d.ssi.rx == 0xABCDEF && (s_d.ssi.sr & 0x20), 1);

    /* TE set within a frame: the transmitter waits for the next frame sync
       [UM 11.3.3.2] (no word sent, no underrun before it), then sends; TE
       cleared stops it at once (a Falcon demo set TE a few instructions
       before its handler wrote TX, with no underrun handler) */
    fresh(0);
    s_d.pcc = 0x1F8;
    s_d.ssi.crb = 0x1000;                               /* TE, mid-frame */
    out = dsp56k_ssi_slot(&s_d, 0, 0, &f);
    CHECK("SSI: TE mid-frame: no word, no underrun", f == 0 && !(s_d.ssi.sr & 0x10) && (s_d.ssi.sr & 0x40), 1);
    s_d.ssi.tx = 0x0A0B0C;
    s_d.ssi.sr &= (uint8_t)~0x40;
    out = dsp56k_ssi_slot(&s_d, 0, DSP56K_SSI_FIRST, &f);
    CHECK("SSI: ... at the frame sync it sends", out == 0x0A0B0C && (f & DSP56K_SSI_TX_VALID) && (s_d.ssi.sr & 0x40), 1);
    out = dsp56k_ssi_slot(&s_d, 0, 0, &f);
    CHECK("SSI: ... then the frame's next slot underruns", (f & DSP56K_SSI_TX_UNDERRUN) && (s_d.ssi.sr & 0x10), 1);
    s_d.ssi.crb = 0;
    s_d.ssi.sr &= (uint8_t)~0x10;
    out = dsp56k_ssi_slot(&s_d, 0, 0, &f);
    s_d.ssi.crb = 0x1000;
    out = dsp56k_ssi_slot(&s_d, 0, 0, &f);
    CHECK("SSI: TE cleared and set again mid-frame: waits again", f == 0 && !(s_d.ssi.sr & 0x10), 1);

    /* a slot of the receiver's clock alone (the Falcon's DMA handshake):
       the word in, RDF, RFS by FIRST; the transmitter and TFS untouched */
    fresh(0);
    s_d.pcc = 0x1F8;
    s_d.ssi.crb = 0x3000;                               /* TE, RE: nothing in TX */
    out = dsp56k_ssi_slot(&s_d, 0, DSP56K_SSI_FIRST, &f);   /* (the transmitter live, its word sent) */
    s_d.ssi.sr &= (uint8_t)~0x9C;                       /* (RDF, TUE, TFS, RFS clear) */
    uint8_t tde = s_d.ssi.sr & 0x40;
    out = dsp56k_ssi_slot(&s_d, 0x123400, DSP56K_SSI_RX_VALID | DSP56K_SSI_RX_ONLY, &f);
    CHECK("SSI: RX only: the word in, RDF", s_d.ssi.rx == 0x123400 && (s_d.ssi.sr & 0x80), 1);
    CHECK("SSI: RX only: nothing sent, no underrun, TDE and TFS as they were",
          out == 0 && f == 0 && !(s_d.ssi.sr & 0x14) && (s_d.ssi.sr & 0x40) == tde, 1);
    out = dsp56k_ssi_slot(&s_d, 0x567800, DSP56K_SSI_RX_VALID | DSP56K_SSI_RX_ONLY | DSP56K_SSI_FIRST, &f);
    CHECK("SSI: RX only: overrun keeps the word, ROE; RFS alone", s_d.ssi.rx == 0x123400 &&
          (s_d.ssi.sr & 0x20) && (s_d.ssi.sr & 0x0C) == 0x08, 1);

    /* the host interface: a DSP word to the host (HTX -> RX), HF2/HF3 */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x08F4AB);                              /* MOVEP #$654321,X:$FFEB (HTX) */
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x654321);
    dsp56k_poke(&s_d, DSP56K_P, 0x102, 0x08F4A8);                              /* MOVEP #$18,X:$FFE8 (HCR: HF2, HF3) */
    dsp56k_poke(&s_d, DSP56K_P, 0x103, 0x000018);
    dsp56k_poke(&s_d, DSP56K_P, 0x104, 0x000087);
    s_d.pbc = 1;
    run_insns(3);
    CHECK("host: RXDF", dsp56k_host_read(&s_d, DSP56K_HOST_ISR) & 1, 1);
    CHECK("host: HF2 HF3 in ISR", dsp56k_host_read(&s_d, DSP56K_HOST_ISR) & 0x18, 0x18);
    uint32_t got = (uint32_t)dsp56k_host_read(&s_d, DSP56K_HOST_RXH) << 16 |
                   (uint32_t)dsp56k_host_read(&s_d, DSP56K_HOST_RXM) << 8 | dsp56k_host_read(&s_d, DSP56K_HOST_RXL);
    CHECK("host: the word", got, 0x654321);
    CHECK("host: RXDF cleared by RXL", dsp56k_host_read(&s_d, DSP56K_HOST_ISR) & 1, 0);
}

/* A loop of one instruction no run can end (d->spin): JCLR on an on-chip
 * register's bit to itself, JMP *: the time to the next event passes at
 * once; not past the SCI timer's tick, not over a pending interrupt, not
 * for a bit in memory */
static int steps_to(uint64_t until)
{
    int n = 0;
    s_d.until = until;
    while (s_d.clk < s_d.until && n < 100000 && !s_d.wait_state) {
        dsp56k_step(&s_d);
        n++;
    }
    return n;
}

static void test_spin(void)
{
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x0AAE86);       /* JCLR #6,X:$FFEE,$0100 (TDE) */
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x000100);
    dsp56k_poke(&s_d, DSP56K_P, 0x102, 0x000087);       /* STOP */
    s_d.pcc = 0x1F8;
    s_d.ssi.crb = 0x1000;                               /* TE */
    s_d.ssi.sr &= (uint8_t)~0x40;                       /* TDE clear: the loop waits */
    uint64_t t0 = s_d.clk;
    int n = steps_to(t0 + 10000);
    CHECK("spin: TDE poll passes to the run's end in one step", n, 1);
    CHECK("spin: ... whole turns of the loop", s_d.clk >= t0 + 10000 && s_d.clk < t0 + 10000 + 6 && s_d.pc == 0x100, 1);
    unsigned f;
    dsp56k_ssi_slot(&s_d, 0, DSP56K_SSI_FIRST, &f);     /* the slot (a frame's first) sends: TDE */
    steps_to(s_d.clk + 100);
    CHECK("spin: TDE set, on to STOP", s_d.wait_state == 2 && s_d.pc == 0x103, 1);

    /* JMP * with the SCI timer's interrupt: each tick still taken */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x0C0100);       /* JMP $0100 */
    dsp56k_poke(&s_d, DSP56K_P, 0x1C, 0x200040);        /* the SCI timer's vector: ADD X0,A */
    s_d.x0 = 0x010000;
    s_d.sr = 0;
    s_d.ipr = 0xC000;
    s_d.pcc = 0x0003;
    s_d.sci.sccr = 0x000F;
    s_d.sci.scr = 0x2000;
    s_d.next_timer = s_d.clk + 1024;
    t0 = s_d.clk;
    n = steps_to(t0 + 1024 * 10 + 100);
    CHECK("spin: JMP * with the SCI timer: ten ticks", dsp56k_acc(&s_d, 0), 0x000A0000000000LL);
    CHECK("spin: ... in few steps", n < 40, 1);

    /* a pending interrupt the loop would take: no skip */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x1C, 0x200040);
    s_d.sr = 0;
    s_d.ipr = 0xC000;
    s_d.pending |= DSP56K_SRC(0x1C);
    t0 = s_d.clk;
    s_d.until = t0 + 10000;
    dsp56k_step(&s_d);
    CHECK("spin: no skip over a pending interrupt", s_d.clk < t0 + 100, 1);

    /* a bit in memory: the program may be waiting for an interrupt's write, but
       that interrupt would come between turns anyway; still, no skip */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x0A1080);       /* JCLR #0,X:$0010,$0100 */
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x000100);
    t0 = s_d.clk;
    s_d.until = t0 + 10000;
    dsp56k_step(&s_d);
    CHECK("spin: a memory bit's poll runs turn by turn", s_d.clk < t0 + 100 && s_d.pc == 0x100, 1);
}

/* dsp56k_idle_until(): a machine's waiting loop passes its time at once, at
 * its first instruction, while A stays as it was; interrupts still taken
 * and back to it; A changed, the clock reached or a reset ends it */
static void test_idle(void)
{
    /* the loop: NOP; JMP $0100 (any loop: the machine has matched its code) */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_set_acc(&s_d, 0, 0x00123456000000LL);
    uint64_t t0 = s_d.clk;
    dsp56k_idle_until(&s_d, 0x100, t0 + 5000);
    int n = steps_to(t0 + 3000);
    CHECK("idle: to the run's end in one step", n, 1);
    CHECK("idle: ... at the loop's start", s_d.clk == t0 + 3000 && s_d.pc == 0x100, 1);
    n = steps_to(t0 + 8000);
    CHECK("idle: to its clock, then the loop runs", s_d.idle_clk == 0 && s_d.clk >= t0 + 8000 && n > 100, 1);

    /* elsewhere in the loop: runs to its start, then waits */
    fresh(0);
    s_d.pc = 0x101;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    t0 = s_d.clk;
    dsp56k_idle_until(&s_d, 0x100, t0 + 5000);
    n = steps_to(t0 + 4000);
    CHECK("idle: from inside the loop: one turn's end, then waits", n, 2);
    CHECK("idle: ... to the run's end", s_d.clk == t0 + 4000 && s_d.pc == 0x100, 1);

    /* the SCI timer's fast interrupt (ADD X0,B): taken each tick, back to waiting */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000000);
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);
    dsp56k_poke(&s_d, DSP56K_P, 0x1C, 0x200048);        /* ADD X0,B */
    s_d.x0 = 0x010000;
    s_d.sr = 0;
    s_d.ipr = 0xC000;
    s_d.pcc = 0x0003;
    s_d.sci.sccr = 0x000F;
    s_d.sci.scr = 0x2000;
    s_d.next_timer = s_d.clk + 1024;
    dsp56k_set_acc(&s_d, 0, 0x00123456000000LL);
    t0 = s_d.clk;
    dsp56k_idle_until(&s_d, 0x100, t0 + 1000000);
    n = steps_to(t0 + 1024 * 10 + 100);
    CHECK("idle: the SCI timer's ten ticks taken", dsp56k_acc(&s_d, 1), 0x000A0000000000LL);
    CHECK("idle: ... in few steps, still waiting", n < 40 && s_d.idle_clk != 0 && s_d.pc == 0x100, 1);
    CHECK("idle: ... A as it was", dsp56k_acc(&s_d, 0), 0x00123456000000LL);

    /* a handler that changes A (ADD X0,A): the wait ends, the loop runs */
    dsp56k_poke(&s_d, DSP56K_P, 0x1C, 0x200040);        /* ADD X0,A */
    t0 = s_d.clk;
    n = steps_to(t0 + 1024 * 2 + 100);
    CHECK("idle: A changed by an interrupt: the loop runs turn by turn", s_d.idle_clk == 0 && n > 100, 1);

    /* a reset ends it */
    fresh(0);
    dsp56k_idle_until(&s_d, 0x100, s_d.clk + 5000);
    dsp56k_set_reset(&s_d, true, 0);
    CHECK("idle: a reset ends it", s_d.idle_clk, 0);
}

/* dsp56k_ssi_frames(): the SSI's frames from the core's own clock, taken at
 * the first instruction boundary at or past each, the run going on across
 * them: a TDE poll's spin and WAIT end there; none while RESET is held */
static unsigned s_nframes;
static uint64_t s_frame_clk[64];
static uint32_t s_frame_tx[64];
static unsigned s_frame_flags[64];

static void frame(void *ctx)
{
    (void)ctx;
    unsigned f, k = s_nframes++;
    uint32_t tx = dsp56k_ssi_slot(&s_d, 0x100 + k, DSP56K_SSI_RX_VALID | DSP56K_SSI_FIRST, &f);
    if (k < 64) {
        s_frame_clk[k] = s_d.clk;
        s_frame_tx[k] = tx;
        s_frame_flags[k] = f;
    }
}

static void test_frames(void)
{
    /* a sender: wait for TDE, write A to TX, A + 1, again */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x0AAE86);       /* JCLR #6,X:$FFEE,$0100 (TDE) */
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x000100);
    dsp56k_poke(&s_d, DSP56K_P, 0x102, 0x08CE2F);       /* MOVEP A,X:<<$FFEF (TX) */
    dsp56k_poke(&s_d, DSP56K_P, 0x103, 0x200040);       /* ADD X0,A */
    dsp56k_poke(&s_d, DSP56K_P, 0x104, 0x0C0100);       /* JMP $0100 */
    s_d.x0 = 1;
    s_d.pcc = 0x1F8;
    s_d.ssi.crb = 0x1000;                               /* TE */
    s_nframes = 0;
    uint64_t t0 = s_d.clk, period = 300;
    dsp56k_ssi_frames(&s_d, frame, t0 + period, period << 32 | 0x80000000u);   /* (300.5 clocks) */
    s_d.until = t0 + 40 * period + 100;
    dsp56k_run(&s_d);
    CHECK("frames: one run, to its end", s_d.clk >= s_d.until && s_d.clk < s_d.until + 8, 1);
    CHECK("frames: all of them", s_nframes, 40);
    int late = 0, words = 0;
    for (unsigned k = 0; k < 40; k++) {
        uint64_t due = t0 + period + (k * (period * 2 + 1)) / 2;
        late += s_frame_clk[k] < due || s_frame_clk[k] >= due + 8;
        words += s_frame_tx[k] == k && s_frame_flags[k] == DSP56K_SSI_TX_VALID;
    }
    CHECK("frames: each at its clock (the poll's spin ends there)", late, 0);
    CHECK("frames: each frame the next word, no underrun", words, 40);

    /* WAIT and the receive interrupt: each frame's word read in its vector */
    fresh(0);
    s_d.pc = 0x100;
    dsp56k_poke(&s_d, DSP56K_P, 0x100, 0x000086);       /* WAIT */
    dsp56k_poke(&s_d, DSP56K_P, 0x101, 0x0C0100);       /* JMP $0100 */
    dsp56k_poke(&s_d, DSP56K_P, 0x0C, 0x084E2F);        /* the SSI's receive vector: MOVEP X:<<$FFEF,A */
    dsp56k_poke(&s_d, DSP56K_P, 0x0D, 0x200040);        /* ADD X0,A (a count in A0... A1 + 1) */
    s_d.x0 = 0;
    s_d.sr = 0;
    s_d.ipr = 0x1000;                                   /* SSI level 0 */
    s_d.pcc = 0x1F8;
    s_d.ssi.crb = 0xA000;                               /* RE, RIE */
    s_nframes = 0;
    t0 = s_d.clk;
    dsp56k_ssi_frames(&s_d, frame, t0 + period, period << 32);
    s_d.until = t0 + 10 * period + 50;
    dsp56k_run(&s_d);
    CHECK("frames: WAIT wakes at each (the word of the tenth in A)", s_nframes == 10 &&
          dsp56k_acc(&s_d, 0) >> 24 == 0x100 + 9 && !(s_d.ssi.sr & 0x20), 1);

    /* RESET held: none, those due dropped; out of it, the machine's catch-up
       at a run's end */
    fresh(0);
    s_nframes = 0;
    t0 = s_d.clk;
    dsp56k_ssi_frames(&s_d, frame, t0 + period, period << 32);
    dsp56k_set_reset(&s_d, true, 0);
    s_d.until = t0 + 5 * period;
    dsp56k_run(&s_d);
    dsp56k_ssi_frames_due(&s_d);
    CHECK("frames: none while RESET is held", s_nframes, 0);
    CHECK("frames: ... the next a period after the reset's run", s_d.frame_next, t0 + 6 * period);
    dsp56k_set_reset(&s_d, false, 0);
    s_d.clk = t0 + 8 * period + 1;
    dsp56k_ssi_frames_due(&s_d);
    CHECK("frames: those due taken by dsp56k_ssi_frames_due()", s_nframes, 3);
    dsp56k_ssi_frames(&s_d, NULL, 0, 0);
    s_d.clk += 10 * period;
    dsp56k_ssi_frames_due(&s_d);
    CHECK("frames: none once off", s_nframes == 3 && s_d.frame_next == UINT64_MAX, 1);
}

/* The ROMs: the transcription's own checks (dsp56k_rom.c) */
static void test_roms(void)
{
    int bad = 0;
    for (int i = 0; i < 128; i++) {                     /* mu-law: G.711's expansion >> 2, << 10 */
        unsigned c = ~(unsigned)i & 0xFF, e = (c >> 4) & 7, m = c & 15;
        unsigned mag = ((((m << 3) + 0x84) << e) - 0x84) >> 2;
        bad += dsp56k_xrom[i] != mag << 10;
    }
    CHECK("X ROM: mu-law", bad, 0);
    CHECK("Y ROM: sine's quarter", dsp56k_yrom[0x40], 0x7FFFFF);
    CHECK("boot ROM: its first word", dsp56k_bootrom[0], 0x62F400);
}

/* A two-word JSR that is a DO loop's last instruction (at LA-1, its second
 * word at LA: allowed [FM DO, Restrictions]; Gloop and Eko System on the
 * Falcon): the loop's end comes first, so each return goes to the loop's
 * start and the last one past the loop, the stack empty after; a JSR
 * elsewhere in a loop as before */
static void test_jsr_at_la(void)
{
    for (int at_la = 1; at_la >= 0; at_la--) {
        fresh(0);
        s_d.pc = 0x100;
        uint32_t prog[] = {
            0x060380, at_la ? 0x000104 : 0x000104,      /* DO #3,LA */
            0, 0, 0,                                    /* the body, below */
            0x000087,                                   /* $0105: STOP */
        };
        if (at_la) {
            prog[2] = 0x200040;                         /* $0102: ADD X0,A */
            prog[3] = 0x0BF080;                         /* $0103: JSR >$0200 (its second word at LA) */
            prog[4] = 0x000200;
        } else {
            prog[2] = 0x0BF080;                         /* $0102: JSR >$0200 */
            prog[3] = 0x000200;
            prog[4] = 0x200040;                         /* $0104: ADD X0,A (at LA) */
        }
        for (unsigned i = 0; i < sizeof(prog) / sizeof(prog[0]); i++) {
            dsp56k_poke(&s_d, DSP56K_P, (uint16_t)(0x100 + i), prog[i]);
        }
        dsp56k_poke(&s_d, DSP56K_P, 0x200, 0x200048);   /* ADD X0,B */
        dsp56k_poke(&s_d, DSP56K_P, 0x201, 0x00000C);   /* RTS */
        s_d.x0 = 1;
        for (int i = 0; i < 100 && !s_d.wait_state; i++) {
            dsp56k_step(&s_d);
        }
        const char *w = at_la ? "JSR at LA" : "JSR inside a loop";
        char name[96];
        snprintf(name, sizeof(name), "%s: three passes", w);
        CHECK(name, dsp56k_acc(&s_d, 0), 3LL << 24);
        snprintf(name, sizeof(name), "%s: three calls", w);
        CHECK(name, dsp56k_acc(&s_d, 1), 3LL << 24);
        snprintf(name, sizeof(name), "%s: the stack empty, LF clear, at the STOP", w);
        CHECK(name, (s_d.sp & 15) == 0 && !(s_d.sr & DSP56K_LF) && s_d.wait_state == 2, 1);
    }
}

int main(void)
{
    test_roms();
    test_boot_host();
    test_boot_eprom();
    test_interrupts();
    test_peripherals();
    test_spin();
    test_idle();
    test_frames();
    test_jsr_at_la();
    printf("cases: %d checks, %d failed\n", s_checks, s_fail);
    return s_fail ? 1 : 0;
}
