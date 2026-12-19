/*
 * x86 core: the 80386 (see include/x86.h), an engine of its own beside
 * x86.c's 8088/8086/286 run loops, which stay as they were.
 *
 * Each instruction has an operand size and an address size of 16 or 32 bits
 * (the code segment's D bit, flipped by 66h and 67h); registers are 32 bits
 * (x86_t's r.d[], the 16- and 8-bit views over them), EIP and EFLAGS too.
 * The arithmetic flags are lazy as in x86.c, in 8, 16 or 32 bits, with the
 * carry worked out from the operands and the result (there's no 33rd bit):
 * lf_op is LF3(kind, width). Memory goes through the segments' direct
 * windows as on the 286, their limits 32 bits wide.
 *
 * Real mode as the 386 has it: segment limits checked (0-FFFF unless
 * something set others: "unreal" segments), IOPL and NT writable in FLAGS,
 * FS and GS, the 66h/67h forms of every instruction, the new instructions
 * (MOVZX, MOVSX, SETcc, BT*, BSF, BSR, SHLD, SHRD, IMUL r,r/m, Jcc rel16/32,
 * LSS/LFS/LGS, CWDE, CDQ, PUSHAD/POPAD, JECXZ), MOV to and from CR0/2/3,
 * DR0-7, TR6/7, instructions up to 15 bytes, #UD for what the 386 doesn't
 * have (the 286's LOADALL among them). Checked by SingleStepTests' 80386
 * suite (test/: ssts -m 386).
 *
 * The 486 (c->i486: X86_80486, X86_80486SX, X86_80486DX2) is this engine
 * with what the 486 added: BSWAP, XADD, CMPXCHG, INVD, WBINVD, INVLPG,
 * CPUID (the DX2's), TR3-TR5, CR0's NE, WP, AM, NW and CD (ET always set),
 * EFLAGS' AC (and ID with CPUID), the alignment check (#AC at CPL 3 while
 * AM and AC are set), #MF for the FPU's errors while NE is set (else its
 * ERROR line, the PC's IRQ 13, as the 386's 387). Its time: the 486's
 * clocks (Intel's i486 tables: CK()), an index register with a base 1 more,
 * each prefix 1; memory through an 8 KB cache's tags and a four-write
 * buffer (the 486's bus, x86_set_cache_bus()) instead of the 386's bus and
 * prefetch queue.
 */
#include <stdlib.h>
#include <string.h>
#include "x86.h"
#include "x87.h"
#include "x386.h"
#include "emudbg.h"

#if X86_HAS_386

#define LIKELY(x)       __builtin_expect(!!(x), 1)
#define UNLIKELY(x)     __builtin_expect(!!(x), 0)
#define INLINE          inline __attribute__((always_inline))
#define NOINLINE        __attribute__((noinline))
#define NORETURN        __attribute__((noreturn))

enum { ES = X86_ES, CS = X86_CS, SS = X86_SS, DS = X86_DS, FS = X86_FS, GS = X86_GS };

/* Registers: r.d[] the 32-bit ones, R16 and R8 their lower parts */
#define R32(i)  (c->r.d[i])
#define R16(i)  (c->r.w[(i) << 1])
#define R8(i)   (c->r.b[(((i) & 3) << 2) | ((i) >> 2)])
#define EAX     R32(0)
#define ECX     R32(1)
#define EDX     R32(2)
#define EBX     R32(3)
#define ESP     R32(4)
#define EBP     R32(5)
#define ESI     R32(6)
#define EDI     R32(7)
#define AX      R16(0)
#define CX      R16(1)
#define DX      R16(2)
#define SP      R16(4)
#define AL      c->r.b[0]
#define AH      c->r.b[1]

#define CF      X86_CF
#define PF      X86_PF
#define AF      X86_AF
#define ZF      X86_ZF
#define SF      X86_SF
#define TF      X86_TF
#define IF      X86_IF
#define DF      X86_DF
#define OF      X86_OF
#define ARITH   (CF | PF | AF | ZF | SF | OF)

#define PE(c)   ((c)->cr0 & X86_CR0_PE)

/* An instruction's clocks: the 386's, the 486's */
#define CK(a, b)    (c->i486 ? (b) : (a))

/* ---- Widths ----
 * w: 0 bytes, 1 words, 2 doublewords
 */
static const uint32_t wmask[3] = { 0xFF, 0xFFFF, 0xFFFFFFFF };
static const uint32_t wsign[3] = { 0x80, 0x8000, 0x80000000 };

/* ---- Lazy flags ---- */

enum { K_NONE, K_ADD, K_SUB, K_LOG, K_INC, K_DEC };
#define LF3(k, w)   ((uint8_t)(((k) << 2) | (w)))
#define LF_KIND(op) ((op) >> 2)
#define LF_W(op)    ((op) & 3)

static inline bool parity_even(uint32_t v)
{
    v &= 0xFF;
    v ^= v >> 4;
    return !((0x6996 >> (v & 0xF)) & 1);
}

static INLINE bool get_cf(const x86_t *c)
{
    const uint32_t a = c->lf_a, b = c->lf_b, r = c->lf_res, s = wsign[LF_W(c->lf_op)];
    switch (LF_KIND(c->lf_op)) {
    case K_ADD: return (((a & b) | ((a | b) & ~r)) & s) != 0;
    case K_SUB: return (((~a & b) | ((~a | b) & r)) & s) != 0;
    case K_LOG: return false;
    default: return (c->eflags & CF) != 0;
    }
}

static INLINE bool get_zf(const x86_t *c)
{
    return c->lf_op ? (c->lf_res & wmask[LF_W(c->lf_op)]) == 0 : (c->eflags & ZF) != 0;
}

static INLINE bool get_sf(const x86_t *c)
{
    return c->lf_op ? (c->lf_res & wsign[LF_W(c->lf_op)]) != 0 : (c->eflags & SF) != 0;
}

static INLINE bool get_pf(const x86_t *c)
{
    return c->lf_op ? parity_even(c->lf_res) : (c->eflags & PF) != 0;
}

static INLINE bool get_of(const x86_t *c)
{
    const uint32_t a = c->lf_a, b = c->lf_b, r = c->lf_res;
    const int w = LF_W(c->lf_op);
    const uint32_t s = wsign[w];
    switch (LF_KIND(c->lf_op)) {
    case K_ADD: return ((a ^ r) & (b ^ r) & s) != 0;
    case K_SUB: return ((a ^ b) & (a ^ r) & s) != 0;
    case K_LOG: return false;
    case K_INC: return (r & wmask[w]) == s;
    case K_DEC: return (r & wmask[w]) == s - 1;
    default: return (c->eflags & OF) != 0;
    }
}

static INLINE bool get_af(const x86_t *c)
{
    switch (LF_KIND(c->lf_op)) {
    case K_NONE: return (c->eflags & AF) != 0;
    case K_LOG: return false;
    default: return ((c->lf_a ^ c->lf_b ^ c->lf_res) & 0x10) != 0;
    }
}

static uint32_t arith_flags(const x86_t *c)
{
    if (c->lf_op == 0) {
        return c->eflags & ARITH;
    }
    return (get_cf(c) ? CF : 0) | (get_pf(c) ? PF : 0) | (get_af(c) ? AF : 0) |
           (get_zf(c) ? ZF : 0) | (get_sf(c) ? SF : 0) | (get_of(c) ? OF : 0);
}

static void materialize(x86_t *c)
{
    if (c->lf_op) {
        c->eflags = (c->eflags & ~ARITH) | arith_flags(c);
        c->lf_op = 0;
    }
}

static INLINE void lazy(x86_t *c, int op, uint32_t res, uint32_t a, uint32_t b)
{
    c->lf_op = (uint8_t)op;
    c->lf_res = res;
    c->lf_a = a;
    c->lf_b = b;
}

/* SF, ZF and PF from a result (of width w), the flags in `which` from
 * `others`, the rest as they were
 */
static void set_szp(x86_t *c, uint32_t v, int w, uint32_t others, uint32_t which)
{
    materialize(c);
    uint32_t f = c->eflags & ~(SF | ZF | PF | which);
    v &= wmask[w];
    f |= v == 0 ? ZF : 0;
    f |= (v & wsign[w]) ? SF : 0;
    f |= parity_even(v) ? PF : 0;
    c->eflags = f | (others & which);
}

static INLINE void set_flag(x86_t *c, uint32_t flag, bool on)
{
    materialize(c);
    c->eflags = on ? (c->eflags | flag) : (c->eflags & ~flag);
}

/* EFLAGS as PUSHFD pushes it: bit 1 set, 3, 5 and 15 clear, VM and RF not
 * pushed (the pushed copy's are 0)
 */
static uint32_t get_eflags(const x86_t *c)
{
    return ((c->eflags & ~ARITH) | arith_flags(c) | 0x0002) & (0x00037FD7 | c->eflags_ext) &
           ~(uint32_t)(X86_RF | X86_VM);
}

uint32_t x386_get_eflags(const x86_t *c)
{
    return ((c->eflags & ~ARITH) | arith_flags(c) | 0x0002) & (0x00037FD7 | c->eflags_ext);
}

static void ac_update(x86_t *c);

/* POPF/IRET: the bits `mask` allows (IOPL only at CPL 0, IF only at CPL <=
 * IOPL in protected mode; all of them in real mode); the 486's AC and ID
 * where the mask has them
 */
static void set_eflags(x86_t *c, uint32_t f, uint32_t mask)
{
    mask &= 0x00037FD5 | c->eflags_ext;
    c->eflags = (c->eflags & ~mask) | (f & mask) | 0x0002;
    c->lf_op = 0;
    if (UNLIKELY(c->i486)) {
        ac_update(c);
    }
}

void x386_set_eflags(x86_t *c, uint32_t f)
{
    set_eflags(c, f, 0x7FD5);
}

static INLINE bool cond(const x86_t *c, int cc)
{
    bool r;
    switch (cc >> 1) {
    case 0: r = get_of(c); break;
    case 1: r = get_cf(c); break;
    case 2: r = get_zf(c); break;
    case 3: r = get_cf(c) || get_zf(c); break;
    case 4: r = get_sf(c); break;
    case 5: r = get_pf(c); break;
    case 6: r = get_sf(c) != get_of(c); break;
    default: r = get_zf(c) || get_sf(c) != get_of(c); break;
    }
    return r ^ (cc & 1);
}

/* ---- Faults ---- */

static NORETURN NOINLINE void fault_err(x86_t *c, int vector, uint16_t error)
{
    c->fault_vector = vector;
    c->fault_error = (uint16_t)(error | (c->ext ? 1 : 0));
    c->fault_has_error = PE(c) && (vector == 8 || (vector >= 10 && vector <= 14) || vector == 17);
    longjmp(c->fault_jmp, 1);
}

static NORETURN NOINLINE void fault(x86_t *c, int vector)
{
    fault_err(c, vector, 0);
}

static NORETURN NOINLINE void undefined(x86_t *c)
{
    fault(c, 6);
}

/* The descriptors' access byte */
enum {
    A_PRESENT = 0x80, A_SEG = 0x10, A_CODE = 0x08,
    A_CONFORM = 0x04, A_DOWN = 0x04, A_RW = 0x02, A_ACCESSED = 0x01,
};

static inline bool exec_only(const x86_seg_t *g)
{
    return (g->access & (A_SEG | A_CODE | A_RW)) == (A_SEG | A_CODE);
}

/* Beyond a segment's limits: interrupt 13 (12 in SS) */
static NORETURN NOINLINE void limit_fault(x86_t *c, int s)
{
    fault(c, s == SS ? 12 : 13);
}

/* ---- Memory: physical addresses ---- */

static NOINLINE uint8_t bus_rd8(x86_t *c, uint32_t lin)
{
    return c->bus.read(c->bus.ctx, lin);
}

static NOINLINE void bus_wr8(x86_t *c, uint32_t lin, uint8_t v)
{
    c->bus.write(c->bus.ctx, lin, v);
}

/* A physical address's page table entry. The table covers 16 MB; past it
 * (the 386DX's and 486s' 32-bit bus) is the bus's, nothing on the AT, but
 * for the top 64 KB of 4 GB, where their reset begins: the BIOS's 64 KB at
 * F0000h, as a PC's boards alias it there (not the 286's copy below 16 MB:
 * that would hide the last 64 KB of 15 MB of extended memory)
 */
static INLINE uintptr_t page_entry(const x86_t *c, uint32_t a)
{
    uint32_t i = a >> X86_PAGE_SHIFT;
    if (LIKELY(i < X86_PAGES)) {
        return c->page[i];
    }
    return a >= 0xFFFF0000u ? c->page[0xF0 | (i & 0x0F)] : (uintptr_t)(X86_NO_READ | X86_NO_WRITE);
}

static INLINE uint8_t phys_rd8(x86_t *c, uint32_t lin)
{
    lin &= c->addr_mask;
    uintptr_t e = page_entry(c, lin);
    if (LIKELY(!(e & X86_NO_READ))) {
        return ((const uint8_t *)(e & ~(uintptr_t)0xFFF))[lin & 0xFFF];
    }
    return bus_rd8(c, lin);
}

static INLINE void phys_wr8(x86_t *c, uint32_t lin, uint8_t v)
{
    lin &= c->addr_mask;
    uintptr_t e = page_entry(c, lin);
    if (LIKELY(!(e & X86_NO_WRITE))) {
        ((uint8_t *)(e & ~(uintptr_t)0xFFF))[lin & 0xFFF] = v;
        return;
    }
    bus_wr8(c, lin, v);
}

static NOINLINE uint32_t phys_rd_bytes(x86_t *c, uint32_t lin, int n)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        v |= (uint32_t)phys_rd8(c, lin + i) << (8 * i);
    }
    return v;
}

static NOINLINE void phys_wr_bytes(x86_t *c, uint32_t lin, uint32_t v, int n)
{
    for (int i = 0; i < n; i++) {
        phys_wr8(c, lin + i, (uint8_t)(v >> (8 * i)));
    }
}

static INLINE uint16_t phys_rd16(x86_t *c, uint32_t lin)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFE)) {
        uintptr_t e = page_entry(c, a);
        if (LIKELY(!(e & X86_NO_READ))) {
            const uint8_t *p = (const uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            return (uint16_t)(p[0] | p[1] << 8);
        }
    }
    return (uint16_t)phys_rd_bytes(c, lin, 2);
}

static INLINE uint32_t phys_rd32(x86_t *c, uint32_t lin)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFC)) {
        uintptr_t e = page_entry(c, a);
        if (LIKELY(!(e & X86_NO_READ))) {
            const uint8_t *p = (const uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        }
    }
    return phys_rd_bytes(c, lin, 4);
}

static INLINE void phys_wr16(x86_t *c, uint32_t lin, uint16_t v)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFE)) {
        uintptr_t e = page_entry(c, a);
        if (LIKELY(!(e & X86_NO_WRITE))) {
            uint8_t *p = (uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            p[0] = (uint8_t)v;
            p[1] = (uint8_t)(v >> 8);
            return;
        }
    }
    phys_wr_bytes(c, lin, v, 2);
}

static INLINE void phys_wr32(x86_t *c, uint32_t lin, uint32_t v)
{
    uint32_t a = lin & c->addr_mask;
    if (LIKELY((a & 0xFFF) <= 0xFFC)) {
        uintptr_t e = page_entry(c, a);
        if (LIKELY(!(e & X86_NO_WRITE))) {
            uint8_t *p = (uint8_t *)(e & ~(uintptr_t)0xFFF) + (a & 0xFFF);
            p[0] = (uint8_t)v;
            p[1] = (uint8_t)(v >> 8);
            p[2] = (uint8_t)(v >> 16);
            p[3] = (uint8_t)(v >> 24);
            return;
        }
    }
    phys_wr_bytes(c, lin, v, 4);
}


/* ---- Paging ----
 *
 * While CR0's PG is set, linear addresses go through the page directory
 * (CR3) and tables to physical ones: P, R/W, U/S (both levels), A and D
 * set as the 386 does, #PF with CR2 and its error code (P, W, U). The 386
 * checks R/W and U/S for CPL 3's accesses only (the 486 R/W for the
 * supervisor's writes too while CR0.WP is set), and an access to a
 * descriptor table, the TSS or an inner stack is the supervisor's (`sv`).
 * A TLB of linear pages caches the walk until CR3 is loaded (a task switch
 * too) or PG changes, as the chip's does.
 */

#define TLB_N   1024

typedef struct {
    uint32_t tag;                   /* the linear page | 1, 0: empty */
    uint32_t phys;                  /* its physical page */
    uint8_t user, rw, dirty;        /* U/S and R/W of both levels; D set */
} tlb_t;

enum { PTE_P = 0x01, PTE_RW = 0x02, PTE_US = 0x04, PTE_A = 0x20, PTE_D = 0x40 };

#define PG(c)   ((c)->cr0 & X86_CR0_PG)
/* The 486's WP (the 386's CR0 reads its reserved bits as 1: bit 16 too) */
#define WP(c)   ((c)->i486 && ((c)->cr0 & X86_CR0_WP))

static void tlb_flush(x86_t *c)
{
    if (c->tlb) {
        memset(c->tlb, 0, sizeof(tlb_t) * TLB_N);
    }
    c->win_n = 0;
    c->resync = true;
}

static NORETURN NOINLINE void page_fault(x86_t *c, uint32_t lin, uint16_t error)
{
    c->cr2 = lin;
    c->fault_vector = 14;
    c->fault_error = error;         /* (no EXT bit: bit 0 is P) */
    c->fault_has_error = true;
    longjmp(c->fault_jmp, 1);
}

/* The walk: the physical address, the PDE's and PTE's bits set */
static NOINLINE uint32_t walk(x86_t *c, uint32_t lin, bool write)
{
    const bool user = c->cpl == 3 && !c->sv;
    const uint16_t err = (uint16_t)((write ? 2 : 0) | (user ? 4 : 0));
    const uint32_t pde_at = (c->cr3 & ~0xFFFu) + ((lin >> 22) << 2);
    uint32_t pde = phys_rd32(c, pde_at);
    if (!(pde & PTE_P)) {
        page_fault(c, lin, err);
    }
    const uint32_t pte_at = (pde & ~0xFFFu) + (((lin >> 12) & 0x3FF) << 2);
    uint32_t pte = phys_rd32(c, pte_at);
    if (!(pte & PTE_P)) {
        page_fault(c, lin, err);
    }
    const bool us = (pde & pte & PTE_US) != 0, rw = (pde & pte & PTE_RW) != 0;
    if (user ? !us || (write && !rw) : write && !rw && WP(c)) {
        page_fault(c, lin, err | 1);
    }
    if (!(pde & PTE_A)) {
        phys_wr32(c, pde_at, pde | PTE_A);
    }
    uint32_t npte = pte | PTE_A | (write ? PTE_D : 0);
    if (npte != pte) {
        phys_wr32(c, pte_at, npte);
    }
    tlb_t *t = &((tlb_t *)c->tlb)[(lin >> 12) & (TLB_N - 1)];
    t->tag = (lin & ~0xFFFu) | 1;
    t->phys = npte & ~0xFFFu;
    t->user = us;
    t->rw = rw;
    t->dirty = (npte & PTE_D) != 0;
    return t->phys | (lin & 0xFFF);
}

/* A linear address's physical one (faults as the access would) */
static INLINE uint32_t xlate(x86_t *c, uint32_t lin, bool write)
{
    const tlb_t *t = &((const tlb_t *)c->tlb)[(lin >> 12) & (TLB_N - 1)];
    if (LIKELY(t->tag == ((lin & ~0xFFFu) | 1))) {
        const bool user = c->cpl == 3 && !c->sv;
        if (LIKELY((!user || t->user) && (!write || (t->dirty && (t->rw || (!user && !WP(c))))))) {
            return t->phys | (lin & 0xFFF);
        }
    }
    return walk(c, lin, write);
}

/* n bytes at lin: each page translated before any byte is read */
static NOINLINE uint32_t paged_rd(x86_t *c, uint32_t lin, int n)
{
    if ((lin & 0xFFF) + (uint32_t)n <= 0x1000) {
        const uint32_t pa = xlate(c, lin, false);
        return n == 1 ? phys_rd8(c, pa) : n == 2 ? phys_rd16(c, pa) : phys_rd32(c, pa);
    }
    const uint32_t end = lin + n - 1;
    const uint32_t pa0 = xlate(c, lin, false), pa1 = xlate(c, end & ~0xFFFu, false);
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        uint32_t a = lin + i;
        v |= (uint32_t)phys_rd8(c, ((a ^ lin) & ~0xFFFu) ? pa1 + (a & 0xFFF) : pa0 + i) << (8 * i);
    }
    return v;
}

static NOINLINE void paged_wr(x86_t *c, uint32_t lin, uint32_t v, int n)
{
    if ((lin & 0xFFF) + (uint32_t)n <= 0x1000) {
        const uint32_t pa = xlate(c, lin, true);
        if (n == 1) {
            phys_wr8(c, pa, (uint8_t)v);
        } else if (n == 2) {
            phys_wr16(c, pa, (uint16_t)v);
        } else {
            phys_wr32(c, pa, v);
        }
        return;
    }
    const uint32_t end = lin + n - 1;
    const uint32_t pa0 = xlate(c, lin, true), pa1 = xlate(c, end & ~0xFFFu, true);
    for (int i = 0; i < n; i++) {
        uint32_t a = lin + i;
        phys_wr8(c, ((a ^ lin) & ~0xFFFu) ? pa1 + (a & 0xFFF) : pa0 + i, (uint8_t)(v >> (8 * i)));
    }
}

/* ---- The 486's cache and bus (time only) ----
 *
 * 8 KB, four ways of 128 sets of 16-byte lines, pseudo-LRU, by physical
 * address; written through, no line taken for a write that misses. A read
 * that misses waits for the bus (the write buffer's writes first), takes
 * the first transfer of its line's fill (fill_first, the data it wants)
 * and leaves the bus busy with the other three (fill_burst each); code
 * waits for one more. Writes go through a buffer of four: each takes the
 * bus for wr_bus, the CPU waits only for a slot. Not cached: the slow
 * window (the ISA bus's video memory: its transfers slow_clk more each,
 * 16 bits wide) and everything while CR0.CD is set. Intel's clocks count a
 * hit; an access across a doubleword 3 more (two cycles).
 */

#define CACHE_SETS  128

typedef struct {
    uint32_t tag[CACHE_SETS][4];    /* the line's address >> 4, plus 1 (0: empty) */
    uint8_t lru[CACHE_SETS];        /* the pseudo-LRU tree: bit 0 the pair, 1 and 2 the way in it */
} cache_t;

static void cache_clear(x86_t *c)
{
    if (c->cache) {
        memset(c->cache, 0, sizeof(cache_t));
    }
    c->code_line = ~0u;
}

static INLINE void cache_touch(cache_t *k, uint32_t set, int w)
{
    /* the tree points away from the way used */
    uint8_t t = k->lru[set];
    if (w < 2) {
        t = (uint8_t)((t & ~3u) | 1 | (w == 0 ? 2 : 0));
    } else {
        t = (uint8_t)((t & ~5u) | (w == 2 ? 4 : 0));
    }
    k->lru[set] = t;
}

static INLINE int cache_way(const cache_t *k, uint32_t line)
{
    const uint32_t *t = k->tag[line & (CACHE_SETS - 1)], want = line + 1;
    return t[0] == want ? 0 : t[1] == want ? 1 : t[2] == want ? 2 : t[3] == want ? 3 : -1;
}

static INLINE bool uncached(const x86_t *c, uint32_t pa)
{
    return pa - c->slow_lo < c->slow_n || (c->cr0 & X86_CR0_CD);
}

/* A read that missed (or isn't cached): `more` bursts past the first
 * transfer before the CPU goes on
 */
static NOINLINE void read_miss(x86_t *c, uint32_t pa, int w, int more)
{
    const int32_t start = c->bus_free > c->clk ? c->bus_free : c->clk;
    if (uncached(c, pa)) {
        int t = c->fill_first;
        if (pa - c->slow_lo < c->slow_n) {
            t += (w == 2 ? 2 : 1) * c->slow_clk;
        }
        c->clk = start + t;
        c->bus_free = start + t;
        return;
    }
    cache_t *k = c->cache;
    const uint32_t line = pa >> 4, set = line & (CACHE_SETS - 1);
    const uint8_t t = k->lru[set];
    const int victim = (t & 1) ? ((t & 4) ? 3 : 2) : ((t & 2) ? 1 : 0);
    k->tag[set][victim] = line + 1;
    cache_touch(k, set, victim);
    c->clk = start + c->fill_first + more * c->fill_burst;
    c->bus_free = start + c->fill_first + 3 * c->fill_burst;
}

static INLINE void cache_read(x86_t *c, uint32_t pa, int w)
{
    cache_t *k = c->cache;
    const uint32_t line = pa >> 4;
    const int way = cache_way(k, line);
    if (LIKELY(way >= 0)) {
        cache_touch(k, line & (CACHE_SETS - 1), way);
        return;
    }
    read_miss(c, pa, w, 0);
}

/* A write: the cache's copy if it has the line, and the bus through the
 * buffer
 */
static INLINE void cache_write(x86_t *c, uint32_t pa, int w)
{
    cache_t *k = c->cache;
    const uint32_t line = pa >> 4;
    const int way = cache_way(k, line);
    if (way >= 0) {
        cache_touch(k, line & (CACHE_SETS - 1), way);
    }
    if (c->wb[c->wb_i] > c->clk) {
        c->clk = c->wb[c->wb_i];    /* (the buffer full: until its oldest is written) */
    }
    int t = c->wr_bus;
    if (UNLIKELY(pa - c->slow_lo < c->slow_n)) {
        t += (w == 2 ? 2 : 1) * c->slow_clk;
    }
    c->bus_free = (c->bus_free > c->clk ? c->bus_free : c->clk) + t;
    c->wb[c->wb_i] = c->bus_free;
    c->wb_i = (uint8_t)((c->wb_i + 1) & 3);
}

static NOINLINE void access_split(x86_t *c, uint32_t pa, int w, bool wr)
{
    /* across a doubleword: two cycles, 3 clocks more, each line its own */
    c->clk += 3;
    const uint32_t end = pa + (1u << w) - 1;
    if (wr) {
        cache_write(c, pa, w);
        if ((end ^ pa) & ~15u) {
            cache_write(c, end, w);
        }
    } else {
        cache_read(c, pa, w);
        if ((end ^ pa) & ~15u) {
            cache_read(c, end, w);
        }
    }
}

/* A data access's time on the 486 (pa physical) */
static INLINE void access_time(x86_t *c, uint32_t pa, int w, bool wr)
{
    if (UNLIKELY(w != 0 && (pa & 3) + (1u << w) > 4)) {
        access_split(c, pa, w, wr);
    } else if (wr) {
        cache_write(c, pa, w);
    } else {
        cache_read(c, pa, w);
    }
}

/* The instruction's code: the lines of its first and last bytes (inside
 * the code window, physical through win_phys), each looked up only when
 * it isn't the line looked up last; a miss waits for its line's first two
 * transfers
 */
static NOINLINE void code_miss(x86_t *c, uint32_t line)
{
    c->code_line = line;
    cache_t *k = c->cache;
    const int way = cache_way(k, line);
    if (way >= 0) {
        cache_touch(k, line & (CACHE_SETS - 1), way);
        return;
    }
    read_miss(c, line << 4, 2, 1);
}

static INLINE void code_time(x86_t *c, uint32_t ip, uint32_t last)
{
    if (UNLIKELY(ip - c->win_lo >= c->win_n)) {
        return;                     /* (from the bus, or the window gone: not timed) */
    }
    const uint32_t l0 = (c->win_phys + ip) >> 4;
    if (UNLIKELY(l0 != c->code_line)) {
        code_miss(c, l0);
    }
    if (last - c->win_lo < c->win_n) {
        const uint32_t l1 = (c->win_phys + last) >> 4;
        if (UNLIKELY(l1 != c->code_line)) {
            code_miss(c, l1);
        }
    }
}

/* The run's clocks start again at 0: the bus's and the buffer's ends too */
static void bus_rebase(x86_t *c, int32_t ran)
{
    c->bus_free = c->bus_free > ran ? c->bus_free - ran : 0;
    for (int i = 0; i < 4; i++) {
        c->wb[i] = c->wb[i] > ran ? c->wb[i] - ran : 0;
    }
}

/* ---- Memory: linear addresses ---- */

static INLINE uint8_t mem_rd8(x86_t *c, uint32_t lin)
{
    return LIKELY(!PG(c)) ? phys_rd8(c, lin) : (uint8_t)paged_rd(c, lin, 1);
}

static INLINE uint16_t mem_rd16(x86_t *c, uint32_t lin)
{
    return LIKELY(!PG(c)) ? phys_rd16(c, lin) : (uint16_t)paged_rd(c, lin, 2);
}

static INLINE uint32_t mem_rd32(x86_t *c, uint32_t lin)
{
    return LIKELY(!PG(c)) ? phys_rd32(c, lin) : paged_rd(c, lin, 4);
}

static INLINE void mem_wr8(x86_t *c, uint32_t lin, uint8_t v)
{
    if (LIKELY(!PG(c))) {
        phys_wr8(c, lin, v);
    } else {
        paged_wr(c, lin, v, 1);
    }
}

static INLINE void mem_wr16(x86_t *c, uint32_t lin, uint16_t v)
{
    if (LIKELY(!PG(c))) {
        phys_wr16(c, lin, v);
    } else {
        paged_wr(c, lin, v, 2);
    }
}

static INLINE void mem_wr32(x86_t *c, uint32_t lin, uint32_t v)
{
    if (LIKELY(!PG(c))) {
        phys_wr32(c, lin, v);
    } else {
        paged_wr(c, lin, v, 4);
    }
}

/* A supervisor's access while it lasts (descriptors, the TSS, inner stacks) */
#define SV_BEGIN    const uint8_t sv_was = c->sv; c->sv = 1
#define SV_END      c->sv = sv_was

/* ---- Memory: segments ---- */

/* Real mode checks a segment's limits only, not its access rights (a code
 * descriptor left in a cache by protected mode is written through in real
 * mode: HIMEM.SYS writes through CS after its trip to protected mode)
 */
static inline bool no_read(const x86_t *c, const x86_seg_t *g)
{
    return PE(c) && exec_only(g);
}

static inline uint32_t write_lo(const x86_t *c, const x86_seg_t *g)
{
    return PE(c) ? g->wlo : g->rlo;
}

static inline uint32_t write_hi(const x86_t *c, const x86_seg_t *g)
{
    return PE(c) ? g->whi : g->rhi;
}

/* A segment's direct window: from offset 0 as far as its pages are one
 * piece of host memory that allows the access, cut to its limits (none
 * for an expand-down segment or an execute-only CS's reads). The pages
 * walked only as far as the limits reach (a real-mode segment's 64 KB:
 * walking a megabyte of conventional memory's one piece at every far
 * jump and interrupt took DOS's keyboard loop 61% of the host's time),
 * the walk kept by base as the 286's are (c->windows)
 */
static NOINLINE void seg_window(x86_t *c, x86_seg_t *g)
{
    g->stale = false;
    if (PG(c) || c->ac_armed) {
        g->rd_lim = g->wr_lim = 0;      /* (paging: every access through the TLB; the
                                           alignment check: through the slow paths) */
        return;
    }
    const uint32_t cap = g->rhi < 0x100000 ? g->rhi + 1 : 0x100000;    /* (1 MB at most) */
    const uint32_t wlo = write_lo(c, g), whi = write_hi(c, g);
    const uint32_t wcap = whi < 0x100000 ? whi + 1 : 0x100000;
    const uint32_t need = cap > wcap ? cap : wcap;
    x86_window_t *w = &c->windows[(g->base >> 4) & 63];
    uint32_t rd, wr;
    if (w->base == g->base && w->gen == c->window_gen &&
        (w->span >= need || (w->rd_lim < w->span && w->wr_lim < w->span))) {
        rd = w->rd_lim;
        wr = w->wr_lim;
    } else {
        uint32_t lin = g->base & c->addr_mask;
        uintptr_t e = page_entry(c, lin);
        const uintptr_t host = (e & ~(uintptr_t)0xFFF) + (lin & 0xFFF);
        uint32_t off = 0;
        bool can_rd = true, can_wr = true;
        rd = wr = 0;
        while (off < need && (can_rd || can_wr)) {
            lin = (g->base + off) & c->addr_mask;
            e = page_entry(c, lin);
            if ((e & ~(uintptr_t)0xFFF) + (lin & 0xFFF) != host + off) {
                break;
            }
            off += 0x1000 - (lin & 0xFFF);
            can_rd &= !(e & X86_NO_READ);
            can_wr &= !(e & X86_NO_WRITE);
            if (can_rd) {
                rd = off;
            }
            if (can_wr) {
                wr = off;
            }
        }
        w->base = g->base;
        w->gen = c->window_gen;
        w->host = host;
        w->rd_lim = rd;
        w->wr_lim = wr;
        w->span = need;
    }
    g->host = w->host;
    g->rd_lim = rd < cap ? rd : cap;
    g->wr_lim = wr < wcap ? wr : wcap;
    if (g->rlo != 0 || no_read(c, g)) {
        g->rd_lim = 0;
    }
    if (wlo != 0 || wlo > whi) {
        g->wr_lim = 0;
    }
}

static INLINE void seg_stale(x86_seg_t *g)
{
    g->rd_lim = g->wr_lim = 0;
    g->stale = true;
}

/* The 486's alignment check is armed while CR0.AM and EFLAGS.AC are both
 * set: the segments lose their windows, so every access takes the slow
 * paths, which check it at CPL 3 (#AC, interrupt 17)
 */
static void ac_update(x86_t *c)
{
    const bool armed = (c->cr0 & X86_CR0_AM) && (c->eflags & X86_AC);
    if (armed != c->ac_armed) {
        c->ac_armed = armed;
        for (int s = 0; s < 6; s++) {
            seg_stale(&c->seg[s]);
        }
    }
}

static NOINLINE void align_check(x86_t *c, uint32_t lin, int n)
{
    if (n > 1 && (lin & (uint32_t)(n - 1)) && c->cpl == 3 && !c->sv) {
        fault_err(c, 17, 0);
    }
}

/* An access of n bytes at off inside [lo, hi] (32 bits: no wrap) */
static INLINE bool inside(uint32_t off, int n, uint32_t lo, uint32_t hi)
{
    return off >= lo && off <= hi && hi - off >= (uint32_t)(n - 1);
}

/* A data access's bus time: the instruction's clocks past Intel's (they
 * count one aligned transfer without wait states), the transfers past one
 * and the wait states (x86_set_dram(): the first transfer's by its DRAM
 * page, the rest in it); the bus's time for the prefetch queue (busy)
 */
static INLINE void bus_time(x86_t *c, uint32_t lin, int w)
{
    const uint32_t page = lin >> c->dram_bits;
    const int t = c->bus_xfers[w * 4 + (lin & 3)], hit = c->ws_hit;
    int extra = 2 * (t - 1) + (page == c->dram_page ? hit : c->ws_miss) + (t - 1) * hit;
    if (UNLIKELY(lin - c->slow_lo < c->slow_n)) {
        extra += (w == 2 ? 2 : 1) * c->slow_clk;      /* (16-bit transfers there) */
    }
    c->dram_page = page;
    c->clk += extra;
    c->busy += 2u + (uint32_t)extra;
}

/* The 386's bus, or the 486's cache (with paging: after the translation,
 * in rd_slow() and wr_slow())
 */
static INLINE void data_time(x86_t *c, uint32_t lin, int w, bool wr)
{
    if (LIKELY(!c->i486)) {
        bus_time(c, lin, w);
    } else if (!PG(c)) {
        access_time(c, lin & c->addr_mask, w, wr);
    }
}
#define BUS(c, g, off, w)   data_time(c, (g)->base + (off), w, false)
#define BUSW(c, g, off, w)  data_time(c, (g)->base + (off), w, true)

static NOINLINE uint32_t rd_slow(x86_t *c, int s, uint32_t off, int n)
{
    x86_seg_t *g = &c->seg[s];
    BUS(c, g, off, n >> 1);
    if (g->stale) {
        seg_window(c, g);
        if (off < g->rd_lim && g->rd_lim - off >= (uint32_t)n) {
            const uint8_t *p = (const uint8_t *)g->host + off;
            uint32_t v = 0;
            for (int i = 0; i < n; i++) {
                v |= (uint32_t)p[i] << (8 * i);
            }
            return v;
        }
    }
    if (UNLIKELY(!inside(off, n, g->rlo, g->rhi) || no_read(c, g))) {
        limit_fault(c, s);
    }
    uint32_t lin = g->base + off;
    if (UNLIKELY(c->ac_armed)) {
        align_check(c, lin, n);
    }
    if (c->i486 && PG(c)) {
        access_time(c, xlate(c, lin, false) & c->addr_mask, n >> 1, false);
    }
    switch (n) {
    case 1: return mem_rd8(c, lin);
    case 2: return mem_rd16(c, lin);
    default: return mem_rd32(c, lin);
    }
}

static NOINLINE void wr_slow(x86_t *c, int s, uint32_t off, uint32_t v, int n)
{
    x86_seg_t *g = &c->seg[s];
    BUSW(c, g, off, n >> 1);
    if (g->stale) {
        seg_window(c, g);
        if (off < g->wr_lim && g->wr_lim - off >= (uint32_t)n) {
            uint8_t *p = (uint8_t *)g->host + off;
            for (int i = 0; i < n; i++) {
                p[i] = (uint8_t)(v >> (8 * i));
            }
            return;
        }
    }
    if (UNLIKELY(!inside(off, n, write_lo(c, g), write_hi(c, g)))) {
        limit_fault(c, s);
    }
    uint32_t lin = g->base + off;
    if (UNLIKELY(c->ac_armed)) {
        align_check(c, lin, n);
    }
    if (c->i486 && PG(c)) {
        access_time(c, xlate(c, lin, true) & c->addr_mask, n >> 1, true);
    }
    switch (n) {
    case 1: mem_wr8(c, lin, (uint8_t)v); break;
    case 2: mem_wr16(c, lin, (uint16_t)v); break;
    default: mem_wr32(c, lin, v); break;
    }
}

static INLINE uint8_t rd8(x86_t *c, int s, uint32_t off)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->rd_lim)) {
        BUS(c, g, off, 0);
        return ((const uint8_t *)g->host)[off];
    }
    return (uint8_t)rd_slow(c, s, off, 1);
}

static INLINE uint16_t rd16(x86_t *c, int s, uint32_t off)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->rd_lim - 1 && g->rd_lim > 1)) {
        BUS(c, g, off, 1);
        const uint8_t *p = (const uint8_t *)g->host + off;
        return (uint16_t)(p[0] | p[1] << 8);
    }
    return (uint16_t)rd_slow(c, s, off, 2);
}

static INLINE uint32_t rd32(x86_t *c, int s, uint32_t off)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->rd_lim - 3 && g->rd_lim > 3)) {
        BUS(c, g, off, 2);
        const uint8_t *p = (const uint8_t *)g->host + off;
        return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
    }
    return rd_slow(c, s, off, 4);
}

static INLINE void wr8(x86_t *c, int s, uint32_t off, uint8_t v)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->wr_lim)) {
        BUSW(c, g, off, 0);
        ((uint8_t *)g->host)[off] = v;
        return;
    }
    wr_slow(c, s, off, v, 1);
}

static INLINE void wr16(x86_t *c, int s, uint32_t off, uint16_t v)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->wr_lim - 1 && g->wr_lim > 1)) {
        BUSW(c, g, off, 1);
        uint8_t *p = (uint8_t *)g->host + off;
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        return;
    }
    wr_slow(c, s, off, v, 2);
}

static INLINE void wr32(x86_t *c, int s, uint32_t off, uint32_t v)
{
    const x86_seg_t *g = &c->seg[s];
    if (LIKELY(off < g->wr_lim - 3 && g->wr_lim > 3)) {
        BUSW(c, g, off, 2);
        uint8_t *p = (uint8_t *)g->host + off;
        p[0] = (uint8_t)v;
        p[1] = (uint8_t)(v >> 8);
        p[2] = (uint8_t)(v >> 16);
        p[3] = (uint8_t)(v >> 24);
        return;
    }
    wr_slow(c, s, off, v, 4);
}

/* By width: 0 byte, 1 word, 2 doubleword */
static INLINE uint32_t rdw(x86_t *c, int s, uint32_t off, int w)
{
    return w == 0 ? rd8(c, s, off) : w == 1 ? rd16(c, s, off) : rd32(c, s, off);
}

static INLINE void wrw(x86_t *c, int s, uint32_t off, uint32_t v, int w)
{
    if (w == 0) {
        wr8(c, s, off, (uint8_t)v);
    } else if (w == 1) {
        wr16(c, s, off, (uint16_t)v);
    } else {
        wr32(c, s, off, v);
    }
}

/* ---- The stack: SP or ESP by SS's B bit ---- */

static INLINE bool stack32(const x86_t *c)
{
    return c->seg[SS].big;
}

static INLINE uint32_t sp_get(const x86_t *c)
{
    return stack32(c) ? c->r.d[4] : c->r.w[8];
}

static INLINE void sp_set(x86_t *c, uint32_t v)
{
    if (stack32(c)) {
        ESP = v;
    } else {
        SP = (uint16_t)v;
    }
}

static INLINE uint32_t sp_mask(const x86_t *c)
{
    return stack32(c) ? 0xFFFFFFFF : 0xFFFF;
}

static INLINE void push16(x86_t *c, uint16_t v)
{
    uint32_t sp = (sp_get(c) - 2) & sp_mask(c);
    wr16(c, SS, sp, v);
    sp_set(c, sp);
}

static INLINE void push32(x86_t *c, uint32_t v)
{
    uint32_t sp = (sp_get(c) - 4) & sp_mask(c);
    wr32(c, SS, sp, v);
    sp_set(c, sp);
}

static INLINE void push(x86_t *c, uint32_t v, bool o32)
{
    if (o32) {
        push32(c, v);
    } else {
        push16(c, (uint16_t)v);
    }
}

/* A segment register: with 32-bit operands ESP moves by 4 but only the
 * selector's 16 bits are written (the 386)
 */
static INLINE void push_sreg(x86_t *c, uint16_t sel, bool o32)
{
    uint32_t sp = (sp_get(c) - (o32 ? 4 : 2)) & sp_mask(c);
    wr16(c, SS, sp, sel);
    sp_set(c, sp);
}

static INLINE uint16_t pop16(x86_t *c)
{
    uint32_t sp = sp_get(c);
    uint16_t v = rd16(c, SS, sp);
    sp_set(c, (sp + 2) & sp_mask(c));
    return v;
}

static INLINE uint32_t pop32(x86_t *c)
{
    uint32_t sp = sp_get(c);
    uint32_t v = rd32(c, SS, sp);
    sp_set(c, (sp + 4) & sp_mask(c));
    return v;
}

static INLINE uint32_t pop(x86_t *c, bool o32)
{
    return o32 ? pop32(c) : pop16(c);
}

/* ---- Instruction fetch ----
 *
 * The bytes through a host pointer as on the 286 (code_t: p the next
 * byte, end where fast reads stop, base the host address of EIP 0), the
 * window a page long and cut to CS's limit; past it, fetch_slow().
 */
typedef struct {
    uintptr_t p, end, base;
} code_t;

#define EIP(q)  ((uint32_t)((q)->p - (q)->base))

static NOINLINE uint8_t fetch_slow(x86_t *c, uint32_t ip)
{
    if (UNLIKELY(ip - c->eip0 >= 15)) {
        fault(c, 13);               /* longer than 15 bytes */
    }
    const x86_seg_t *g = &c->seg[CS];
    if (UNLIKELY(ip > g->rhi || ip < g->rlo)) {
        fault(c, 13);
    }
    uint32_t lin = g->base + ip;
    if (PG(c)) {
        lin = xlate(c, lin, false);         /* (a window of this page alone) */
    }
    lin &= c->addr_mask;
    uintptr_t e = page_entry(c, lin);
    if (e & X86_NO_READ) {
        c->win_n = 0;
        c->fetch[0] = c->fetch[1] = (uintptr_t)ip + 1;
        c->fetch[2] = 0;
        return c->bus.read(c->bus.ctx, lin);
    }
    uint32_t n = 0x1000 - (lin & 0xFFF);
    if (n - 1 > g->rhi - ip) {
        n = g->rhi - ip + 1;
    }
    uintptr_t host = (e & ~(uintptr_t)0xFFF) + (lin & 0xFFF);
    c->win_lo = ip;
    c->win_n = n;
    c->win_phys = lin - ip;
    c->win_base = host - ip;
    c->win_end = host + n;
    c->fetch[0] = host + 1;
    c->fetch[1] = host + n;
    c->fetch[2] = host - ip;
    if (c->resync) {
        /* (the 15-byte limit: no fast reads past the instruction's 15th) */
        uintptr_t cap = host + (15 - (ip - c->eip0));
        if (c->fetch[1] > cap) {
            c->fetch[1] = cap;
        }
    }
    return *(const uint8_t *)host;
}

static INLINE uint8_t fetch8(x86_t *c, code_t *q)
{
    if (LIKELY(q->p < q->end)) {
        return *(const uint8_t *)q->p++;
    }
    uint8_t b = fetch_slow(c, EIP(q));
    q->p = c->fetch[0];
    q->end = c->fetch[1];
    q->base = c->fetch[2];
    return b;
}

static INLINE uint16_t fetch16(x86_t *c, code_t *q)
{
    if (LIKELY(q->p + 1 < q->end)) {
        const uint8_t *b = (const uint8_t *)q->p;
        q->p += 2;
        return (uint16_t)(b[0] | b[1] << 8);
    }
    uint16_t lo = fetch8(c, q);
    return (uint16_t)(lo | fetch8(c, q) << 8);
}

static INLINE uint32_t fetch32(x86_t *c, code_t *q)
{
    if (LIKELY(q->p + 3 < q->end)) {
        const uint8_t *b = (const uint8_t *)q->p;
        q->p += 4;
        return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24;
    }
    uint32_t lo = fetch16(c, q);
    return lo | (uint32_t)fetch16(c, q) << 16;
}

static INLINE uint32_t fetchw(x86_t *c, code_t *q, bool o32)
{
    return o32 ? fetch32(c, q) : fetch16(c, q);
}

static INLINE void code_start(x86_t *c, code_t *q, uint32_t ip)
{
    c->resync = false;
    if (LIKELY(ip - c->win_lo < c->win_n)) {
        q->base = c->win_base;
        q->p = q->base + ip;
        q->end = c->win_end;
    } else {
        q->base = 0;
        q->p = q->end = ip;
    }
}

/* ---- Segments ---- */

static void real_seg(x86_t *c, int s, uint16_t sel)
{
    x86_seg_t *g = &c->seg[s];
    g->sel = sel;
    g->base = (uint32_t)sel << 4;
    seg_stale(g);
    if (s == CS) {
        c->win_n = 0;
        c->resync = true;
    }
}

static void pm_load_seg(x86_t *c, int s, uint16_t sel);

#define VM86(c) ((c)->eflags & X86_VM)

/* A segment as V86 mode's: base sel x 16, 64 KB, a ring 3 data segment's
 * rights (CS too: written through as in real mode)
 */
static void v86_seg(x86_t *c, int s, uint16_t sel)
{
    x86_seg_t *g = &c->seg[s];
    g->sel = sel;
    g->base = (uint32_t)sel << 4;
    g->rlo = g->wlo = 0;
    g->rhi = g->whi = 0xFFFF;
    g->access = 0xF3;
    g->big = false;
    seg_stale(g);
    if (s == CS) {
        c->win_n = 0;
        c->resync = true;
    }
}

static INLINE void load_seg(x86_t *c, int s, uint16_t sel)
{
    if (UNLIKELY(PE(c))) {
        if (VM86(c)) {
            real_seg(c, s, sel);    /* (V86: as real mode, the caches V86's) */
        } else {
            pm_load_seg(c, s, sel);
        }
        return;
    }
    /* Real mode: only the base changes (the limits stay as they were:
     * "unreal" segments)
     */
    real_seg(c, s, sel);
}

/* ---- ModR/M ---- */

typedef struct {
    uint8_t mod, reg, rm;
    uint8_t seg;
    uint32_t off;
} modrm_t;

/* The effective address. 16-bit forms as the 8086's, the offset wrapping
 * at 64 KB; 32-bit ones with the SIB byte and 32-bit displacements. The
 * SIB rows with no index (100) but a scale: the 386EX scales the base
 * (the suite's hardware does so; Intel's tables leave them out). The 486
 * takes a clock more for a base with an index.
 */
static INLINE void decode(x86_t *c, code_t *q, modrm_t *m, int so, bool a32)
{
    uint8_t b = fetch8(c, q);
    m->mod = b >> 6;
    m->reg = (b >> 3) & 7;
    m->rm = b & 7;
    if (m->mod == 3) {
        m->seg = DS;
        m->off = 0;
        return;
    }
    uint32_t off;
    uint8_t seg = DS;
    if (!a32) {
        switch (m->rm) {
        case 0: off = (uint32_t)R16(3) + R16(6); break;
        case 1: off = (uint32_t)R16(3) + R16(7); break;
        case 2: off = (uint32_t)R16(5) + R16(6); seg = SS; break;
        case 3: off = (uint32_t)R16(5) + R16(7); seg = SS; break;
        case 4: off = R16(6); break;
        case 5: off = R16(7); break;
        case 6:
            if (m->mod == 0) {
                off = fetch16(c, q);
            } else {
                off = R16(5);
                seg = SS;
            }
            break;
        default: off = R16(3); break;
        }
        if (m->mod == 1) {
            off += (uint32_t)(int32_t)(int8_t)fetch8(c, q);
        } else if (m->mod == 2) {
            off += fetch16(c, q);
        }
        off &= 0xFFFF;
        if (m->rm < 4) {
            c->clk += c->i486;      /* ([BX+SI] and the like) */
        }
    } else {
        if (m->rm == 4) {
            uint8_t sib = fetch8(c, q);
            int scale = sib >> 6, index = (sib >> 3) & 7, base = sib & 7;
            if (base == 5 && m->mod == 0) {
                off = fetch32(c, q);
            } else {
                off = R32(base);
                if (base == 4 || base == 5) {
                    seg = SS;
                }
            }
            if (index != 4) {
                off += R32(index) << scale;
                if (!(base == 5 && m->mod == 0)) {
                    c->clk += c->i486;
                }
            } else if (scale != 0 && !(base == 5 && m->mod == 0)) {
                off = off << scale;     /* (the undefined rows: the base scaled) */
            }
        } else if (m->rm == 5 && m->mod == 0) {
            off = fetch32(c, q);
        } else {
            off = R32(m->rm);
            if (m->rm == 5) {
                seg = SS;
            }
        }
        if (m->mod == 1) {
            off += (uint32_t)(int32_t)(int8_t)fetch8(c, q);
        } else if (m->mod == 2) {
            off += fetch32(c, q);
        }
    }
    m->seg = so >= 0 ? (uint8_t)so : seg;
    m->off = off;
}

static INLINE uint32_t reg_get(x86_t *c, int r, int w)
{
    return w == 0 ? R8(r) : w == 1 ? R16(r) : R32(r);
}

static INLINE void reg_set(x86_t *c, int r, uint32_t v, int w)
{
    if (w == 0) {
        R8(r) = (uint8_t)v;
    } else if (w == 1) {
        R16(r) = (uint16_t)v;
    } else {
        R32(r) = v;
    }
}

static INLINE uint32_t get_rm(x86_t *c, const modrm_t *m, int w)
{
    return m->mod == 3 ? reg_get(c, m->rm, w) : rdw(c, m->seg, m->off, w);
}

static INLINE void set_rm(x86_t *c, const modrm_t *m, uint32_t v, int w)
{
    if (m->mod == 3) {
        reg_set(c, m->rm, v, w);
    } else {
        wrw(c, m->seg, m->off, v, w);
    }
}

/* ---- Arithmetic ---- */

/* ADD OR ADC SBB AND SUB XOR CMP on width w */
static INLINE uint32_t alu(x86_t *c, int op, uint32_t a, uint32_t b, int w)
{
    const uint32_t mask = wmask[w];
    uint32_t r;
    switch (op) {
    case 0: r = (a + b) & mask; lazy(c, LF3(K_ADD, w), r, a, b); break;
    case 1: r = a | b; lazy(c, LF3(K_LOG, w), r, a, b); break;
    case 2: {
        uint32_t cin = get_cf(c);
        r = (a + b + cin) & mask;
        lazy(c, LF3(K_ADD, w), r, a, b);
        break;
    }
    case 3: {
        uint32_t cin = get_cf(c);
        r = (a - b - cin) & mask;
        lazy(c, LF3(K_SUB, w), r, a, b);
        break;
    }
    case 4: r = a & b; lazy(c, LF3(K_LOG, w), r, a, b); break;
    case 5: case 7: r = (a - b) & mask; lazy(c, LF3(K_SUB, w), r, a, b); break;
    default: r = a ^ b; lazy(c, LF3(K_LOG, w), r, a, b); break;
    }
    return r;
}

static INLINE uint32_t inc(x86_t *c, uint32_t a, int w)
{
    materialize(c);                 /* (CF kept in eflags) */
    uint32_t r = (a + 1) & wmask[w];
    lazy(c, LF3(K_INC, w), r, a, 1);
    return r;
}

static INLINE uint32_t dec(x86_t *c, uint32_t a, int w)
{
    materialize(c);
    uint32_t r = (a - 1) & wmask[w];
    lazy(c, LF3(K_DEC, w), r, a, 1);
    return r;
}

/* ROL ROR RCL RCR SHL SHR SAL SAR: the count masked to 5 bits */
static uint32_t shift(x86_t *c, int op, uint32_t v, unsigned count, int w)
{
    const int bits = 8 << w;
    const uint32_t mask = wmask[w], sign = wsign[w];
    count &= 31;
    if (count == 0) {
        return v;
    }
    materialize(c);
    uint32_t f = c->eflags;
    uint32_t r = v & mask;
    bool cf = (f & CF) != 0;
    switch (op) {
    case 0: {       /* ROL */
        unsigned n = count % bits;
        if (n) {
            r = ((r << n) | (r >> (bits - n))) & mask;
        }
        cf = r & 1;
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | ((((r & sign) != 0) ^ cf) ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 1: {       /* ROR */
        unsigned n = count % bits;
        if (n) {
            r = ((r >> n) | (r << (bits - n))) & mask;
        }
        cf = (r & sign) != 0;
        bool b2 = (r & (sign >> 1)) != 0;
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | ((cf ^ b2) ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 2: {       /* RCL: through CF, bits + 1 wide */
        unsigned n = count % (bits + 1);
        for (unsigned i = 0; i < n; i++) {
            bool out = (r & sign) != 0;
            r = ((r << 1) | cf) & mask;
            cf = out;
        }
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | ((((r & sign) != 0) ^ cf) ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 3: {       /* RCR: OF the result's top two bits apart, for any count
                       (one that rotates nothing too) */
        unsigned n = count % (bits + 1);
        for (unsigned i = 0; i < n; i++) {
            bool out = r & 1;
            r = (r >> 1) | (cf ? sign : 0);
            cf = out;
        }
        bool of = ((r & sign) != 0) ^ ((r & (sign >> 1)) != 0);
        f = (f & ~(CF | OF)) | (cf ? CF : 0) | (of ? OF : 0);
        c->eflags = f;
        return r;
    }
    case 4: case 6: {   /* SHL, SAL; past the width (bytes and words) a
                           multiple of it shifts by the width, others leave
                           CF clear (the 386EX) */
        if (count <= (unsigned)bits) {
            cf = (r >> (bits - count)) & 1;
            r = count < 32 ? (r << count) & mask : 0;
        } else {
            cf = (count % bits) == 0 && (r & 1);
            r = 0;
        }
        bool of = ((r & sign) != 0) ^ cf;
        f = (f & ~(CF | OF | AF)) | (cf ? CF : 0) | (of ? OF : 0);
        c->eflags = f;
        set_szp(c, r, w, 0, 0);
        return r;
    }
    case 5: {       /* SHR: OF the result's top two bits apart (the original's
                       top bit for a count of 1) */
        if (count <= (unsigned)bits) {
            cf = (r >> (count - 1)) & 1;
            r = count < 32 ? r >> count : 0;
        } else {
            cf = (count % bits) == 0 && (r & sign);
            r = 0;
        }
        bool of = ((r & sign) != 0) ^ ((r & (sign >> 1)) != 0);
        f = (f & ~(CF | OF | AF)) | (cf ? CF : 0) | (of ? OF : 0);
        c->eflags = f;
        set_szp(c, r, w, 0, 0);
        return r;
    }
    default: {      /* SAR */
        int32_t s = (int32_t)(r << (32 - bits)) >> (32 - bits);
        unsigned n = count < (unsigned)bits ? count : (unsigned)bits;
        cf = (s >> (n - 1)) & 1;
        s >>= (n < 32 ? n : 31);
        r = (uint32_t)s & mask;
        f = (f & ~(CF | OF | AF)) | (cf ? CF : 0);
        c->eflags = f;
        set_szp(c, r, w, 0, 0);
        return r;
    }
    }
}

/* SHLD/SHRD: dst shifted, bits from src coming in (count mod 32) */
static uint32_t shiftd(x86_t *c, bool left, uint32_t dst, uint32_t src, unsigned count, int w)
{
    const int bits = 8 << w;
    count &= 31;
    if (count == 0) {
        return dst;
    }
    materialize(c);
    uint32_t r;
    bool cf;
    const uint32_t sign = wsign[w];
    if (w == 1) {
        /* 16 bits, counts up to 31: a 48-bit pattern, dst:src:src shifted
         * left (src:src:dst right), as the 386EX does for counts over 16
         */
        const uint64_t d = dst & 0xFFFF, sr = src & 0xFFFF;
        if (left) {
            uint64_t y = ((d << 32) | (sr << 16) | sr) << count;
            r = (uint32_t)(y >> 32) & 0xFFFF;
            cf = (y >> 48) & 1;
        } else {
            uint64_t x = (sr << 32) | (sr << 16) | d;
            r = (uint32_t)(x >> count) & 0xFFFF;
            cf = (x >> (count - 1)) & 1;
        }
    } else {
        if (left) {
            uint64_t y = (((uint64_t)dst << 32) | src) << count;
            r = (uint32_t)(y >> 32);
            cf = (dst >> (32 - count)) & 1;
        } else {
            uint64_t y = (((uint64_t)src << 32) | dst) >> count;
            r = (uint32_t)y;
            cf = (dst >> (count - 1)) & 1;
        }
    }
    (void)bits;
    bool of = ((r ^ dst) & sign) != 0;
    c->eflags = (c->eflags & ~(CF | OF | AF)) | (cf ? CF : 0) | (of ? OF : 0);
    set_szp(c, r, w, 0, 0);
    return r;
}

static NOINLINE void div_error(x86_t *c)
{
    fault(c, 0);
}

/* MUL IMUL DIV IDIV (group 3's /4-/7) on width w */
/* A multiply's clocks (register forms; memory 3 more): the 386's early
 * out, by the multiplier m's top bit: max(ceil(log2 |m|), 3) + 6, 9 for 0
 * (Intel's 386 reference); signed for IMUL
 */
static uint32_t mul_clocks(uint32_t m, bool sign, int w)
{
    const int bits = w == 0 ? 8 : w == 1 ? 16 : 32;
    if (bits < 32) {
        m &= (1u << bits) - 1;
        if (sign && (m >> (bits - 1))) {
            m |= ~0u << bits;       /* (sign-extended) */
        }
    }
    if (sign && (int32_t)m < 0) {
        m = 0u - m;
    }
    if (m == 0) {
        return 9;
    }
    int l = m == 1 ? 0 : 32 - __builtin_clz(m - 1);     /* ceil(log2 m) */
    return (uint32_t)((l > 3 ? l : 3) + 6);
}

/* MUL, IMUL (early out), DIV, IDIV (fixed): byte, word, doubleword */
static uint32_t muldiv_clocks(int op, uint32_t v, int w)
{
    static const uint8_t div[2][3] = { { 14, 22, 38 }, { 19, 27, 43 } };
    return op < 6 ? mul_clocks(v, op == 5, w) : div[op == 7][w];
}

/* The 486's: MUL and IMUL 13 to 18, 26, 42 by the multiplier (the 386's
 * early out, 4 more), DIV and IDIV fixed; a memory operand none more
 */
static uint32_t muldiv486_clocks(int op, uint32_t v, int w)
{
    static const uint8_t div[2][3] = { { 16, 24, 40 }, { 19, 27, 43 } };
    return op < 6 ? mul_clocks(v, op == 5, w) + 4 : div[op == 7][w];
}

static void muldiv(x86_t *c, int op, uint32_t v, int w)
{
    materialize(c);
    switch (op) {
    case 4: {       /* MUL */
        bool hi;
        if (w == 0) {
            uint16_t r = (uint16_t)(AL * (uint8_t)v);
            AX = r;
            hi = (r >> 8) != 0;
            set_szp(c, (uint32_t)AH, 0, 0, 0);
        } else if (w == 1) {
            uint32_t r = (uint32_t)AX * (uint16_t)v;
            AX = (uint16_t)r;
            DX = (uint16_t)(r >> 16);
            hi = (r >> 16) != 0;
            set_szp(c, (uint32_t)AX, 1, 0, 0);
        } else {
            uint64_t r = (uint64_t)EAX * v;
            EAX = (uint32_t)r;
            EDX = (uint32_t)(r >> 32);
            hi = (r >> 32) != 0;
            set_szp(c, EAX, 2, 0, 0);
        }
        c->eflags = (c->eflags & ~(CF | OF)) | (hi ? CF | OF : 0);
        break;
    }
    case 5: {       /* IMUL */
        bool over;
        if (w == 0) {
            int16_t r = (int16_t)((int8_t)AL * (int8_t)v);
            AX = (uint16_t)r;
            over = r != (int8_t)r;
            set_szp(c, (uint32_t)AH, 0, 0, 0);
        } else if (w == 1) {
            int32_t r = (int32_t)(int16_t)AX * (int16_t)v;
            AX = (uint16_t)r;
            DX = (uint16_t)((uint32_t)r >> 16);
            over = r != (int16_t)r;
            set_szp(c, (uint32_t)AX, 1, 0, 0);
        } else {
            int64_t r = (int64_t)(int32_t)EAX * (int32_t)v;
            EAX = (uint32_t)r;
            EDX = (uint32_t)((uint64_t)r >> 32);
            over = r != (int32_t)r;
            set_szp(c, EAX, 2, 0, 0);
        }
        c->eflags = (c->eflags & ~(CF | OF)) | (over ? CF | OF : 0);
        break;
    }
    case 6: {       /* DIV */
        if (w == 0) {
            uint8_t d = (uint8_t)v;
            if (d == 0 || AX / d > 0xFF) {
                div_error(c);
            }
            uint16_t n = AX;
            AL = (uint8_t)(n / d);
            AH = (uint8_t)(n % d);
        } else if (w == 1) {
            uint16_t d = (uint16_t)v;
            uint32_t n = (uint32_t)DX << 16 | AX;
            if (d == 0 || n / d > 0xFFFF) {
                div_error(c);
            }
            AX = (uint16_t)(n / d);
            DX = (uint16_t)(n % d);
        } else {
            uint64_t n = (uint64_t)EDX << 32 | EAX;
            if (v == 0 || n / v > 0xFFFFFFFFu) {
                div_error(c);
            }
            EAX = (uint32_t)(n / v);
            EDX = (uint32_t)(n % v);
        }
        break;
    }
    default: {      /* IDIV */
        if (w == 0) {
            int8_t d = (int8_t)v;
            int16_t n = (int16_t)AX;
            if (d == 0) {
                div_error(c);
            }
            int32_t qt = n / d;
            if (qt > 127 || qt < -128) {
                div_error(c);
            }
            AL = (uint8_t)qt;
            AH = (uint8_t)(n % d);
        } else if (w == 1) {
            int16_t d = (int16_t)v;
            int32_t n = (int32_t)((uint32_t)DX << 16 | AX);
            if (d == 0) {
                div_error(c);
            }
            int64_t qt = (int64_t)n / d;
            if (qt > 32767 || qt < -32768) {
                div_error(c);
            }
            AX = (uint16_t)qt;
            DX = (uint16_t)((int64_t)n % d);
        } else {
            int32_t d = (int32_t)v;
            int64_t n = (int64_t)((uint64_t)EDX << 32 | EAX);
            if (d == 0 || (n == INT64_MIN && d == -1)) {
                div_error(c);
            }
            int64_t qt = n / d;
            if (qt > 2147483647LL || qt < -2147483648LL) {
                div_error(c);
            }
            EAX = (uint32_t)qt;
            EDX = (uint32_t)(n % d);
        }
        break;
    }
    }
}

/* IMUL r, r/m (, imm): the low half, CF and OF if it didn't fit */
static uint32_t imul2(x86_t *c, uint32_t a, uint32_t b, int w)
{
    materialize(c);
    bool over;
    uint32_t r;
    if (w == 1) {
        int32_t x = (int32_t)(int16_t)a * (int16_t)b;
        r = (uint16_t)x;
        over = x != (int16_t)x;
    } else {
        int64_t x = (int64_t)(int32_t)a * (int32_t)b;
        r = (uint32_t)x;
        over = x != (int32_t)x;
    }
    set_szp(c, r, w, 0, 0);
    c->eflags = (c->eflags & ~(CF | OF)) | (over ? CF | OF : 0);
    return r;
}

/* ---- BCD ---- */

static void daa(x86_t *c)
{
    materialize(c);
    uint8_t al = AL;
    bool cf = c->eflags & CF, af = c->eflags & AF;
    bool ncf = false, naf = false;
    if ((al & 0x0F) > 9 || af) {
        AL = (uint8_t)(AL + 6);
        ncf = cf || al > 0xF9;
        naf = true;
    }
    if (al > 0x99 || cf) {
        AL = (uint8_t)(AL + 0x60);
        ncf = true;
    }
    uint8_t r = AL;
    bool of = (~al & r & 0x80) != 0;
    set_szp(c, r, 0, (ncf ? CF : 0) | (naf ? AF : 0) | (of ? OF : 0), CF | AF | OF);
}

static void das(x86_t *c)
{
    materialize(c);
    uint8_t al = AL;
    bool cf = c->eflags & CF, af = c->eflags & AF;
    bool ncf = false, naf = false;
    if ((al & 0x0F) > 9 || af) {
        AL = (uint8_t)(AL - 6);
        ncf = cf || al < 6;
        naf = true;
    }
    if (al > 0x99 || cf) {
        AL = (uint8_t)(AL - 0x60);
        ncf = true;
    }
    uint8_t r = AL;
    bool of = (al & ~r & 0x80) != 0;
    set_szp(c, r, 0, (ncf ? CF : 0) | (naf ? AF : 0) | (of ? OF : 0), CF | AF | OF);
}

static void aaa(x86_t *c)
{
    materialize(c);
    bool adj = (AL & 0x0F) > 9 || (c->eflags & AF);
    if (adj) {
        AX = (uint16_t)(AX + 0x106);
    }
    AL &= 0x0F;
    set_szp(c, AL, 0, adj ? CF | AF : 0, CF | AF);
}

static void aas(x86_t *c)
{
    materialize(c);
    bool adj = (AL & 0x0F) > 9 || (c->eflags & AF);
    if (adj) {
        AX = (uint16_t)(AX - 6);
        AH--;
    }
    AL &= 0x0F;
    set_szp(c, AL, 0, adj ? CF | AF : 0, CF | AF);
}

/* ---- I/O (IOPL and the TSS's bitmap come with protected mode) ---- */

static uint8_t in8(x86_t *c, uint16_t port)
{
    return c->bus.in(c->bus.ctx, port);
}

static void out8(x86_t *c, uint16_t port, uint8_t v)
{
    c->bus.out(c->bus.ctx, port, v);
}

static uint16_t in16(x86_t *c, uint16_t port)
{
    if (c->bus.inw) {
        return c->bus.inw(c->bus.ctx, port);
    }
    uint16_t lo = in8(c, port);
    return (uint16_t)(lo | in8(c, (uint16_t)(port + 1)) << 8);
}

static void out16(x86_t *c, uint16_t port, uint16_t v)
{
    if (c->bus.outw) {
        c->bus.outw(c->bus.ctx, port, v);
        return;
    }
    out8(c, port, (uint8_t)v);
    out8(c, (uint16_t)(port + 1), (uint8_t)(v >> 8));
}

static uint32_t in_w(x86_t *c, uint16_t port, int w)
{
    if (w == 0) {
        return in8(c, port);
    }
    if (w == 1) {
        return in16(c, port);
    }
    uint32_t lo = in16(c, port);
    return lo | (uint32_t)in16(c, (uint16_t)(port + 2)) << 16;
}

static void out_w(x86_t *c, uint16_t port, uint32_t v, int w)
{
    if (w == 0) {
        out8(c, port, (uint8_t)v);
    } else if (w == 1) {
        out16(c, port, (uint16_t)v);
    } else {
        out16(c, port, (uint16_t)v);
        out16(c, (uint16_t)(port + 2), (uint16_t)(v >> 16));
    }
}

/* IP past the instruction's bytes so far (before what reads EIP) */
static INLINE void sync(x86_t *c, const code_t *q)
{
    c->eip = EIP(q);
}

/* ---- Control transfer ---- */

static INLINE void set_ip(x86_t *c, uint32_t ip)
{
    c->eip = ip;
    c->ip_set = true;
    c->resync = true;
}

/* A near jump: inside CS's limit, or #GP (EIP not changed). Intel's
 * clocks for a transfer of control are n + m, m the next instruction's
 * components (opcode bytes, ModR/M, SIB, the displacement, the immediate),
 * which it decodes after the queue's refill: 2, a typical count
 */
#define M_NEXT  2
static INLINE void jump(x86_t *c, code_t *q, uint32_t ip)
{
    const x86_seg_t *g = &c->seg[CS];
    if (UNLIKELY(ip > g->rhi || ip < g->rlo)) {
        fault(c, 13);
    }
    c->clk += CK(M_NEXT, 0);
    c->flush = true;                /* (the queue starts again at the target) */
    if (LIKELY(ip - c->win_lo < c->win_n)) {
        q->base = c->win_base;
        q->p = q->base + ip;
        q->end = c->win_end;
        return;
    }
    set_ip(c, ip);
}

/* ---- Protected mode ----
 *
 * As on the 286 (x86.c), out of the run loops: segment loads, far
 * transfers, interrupts and task switches check everything before they
 * change anything, but a task switch, whose faults after the new task's
 * registers are in belong to it. Descriptors are the 386's (a 286's has
 * bytes 6-7 zero: the same reading); gates and TSSs of both kinds, a gate's
 * kind deciding the size of what it pushes.
 */

typedef struct {
    uint32_t addr;                  /* where it is (linear) */
    uint32_t lo, hi;                /* its two doublewords */
} desc_t;

#define SEL(sel)    ((uint16_t)((sel) & 0xFFFC))
#define A_DPL(a)    (((a) >> 5) & 3)
#define IOPL(c)     (((c)->eflags >> 12) & 3)

/* System descriptor types (access & 1F) */
enum {
    T_TSS16 = 0x01, T_LDT = 0x02, T_TSS16_BUSY = 0x03, T_CALL16 = 0x04, T_TASK = 0x05,
    T_INT16 = 0x06, T_TRAP16 = 0x07, T_TSS32 = 0x09, T_TSS32_BUSY = 0x0B, T_CALL32 = 0x0C,
    T_INT32 = 0x0E, T_TRAP32 = 0x0F,
};

enum { SW_JMP, SW_CALL, SW_IRET, SW_INT };

static inline uint8_t d_acc(const desc_t *d)
{
    return (uint8_t)(d->hi >> 8);
}

static inline uint32_t d_base(const desc_t *d)
{
    return (d->lo >> 16) | ((d->hi & 0xFF) << 16) | (d->hi & 0xFF000000);
}

/* The limit in bytes (G: 4 KB units) */
static inline uint32_t d_limit(const desc_t *d)
{
    uint32_t l = (d->lo & 0xFFFF) | (d->hi & 0x000F0000);
    return (d->hi & 0x00800000) ? (l << 12) | 0xFFF : l;
}

static inline bool d_big(const desc_t *d)
{
    return (d->hi >> 22) & 1;
}

/* Gates: selector, offset (32 bits for the 386's), the 386's kind */
static inline uint16_t g_sel(const desc_t *d)
{
    return (uint16_t)(d->lo >> 16);
}

static inline bool g_386(const desc_t *d)
{
    return (d_acc(d) & 0x08) != 0;
}

static inline uint32_t g_off(const desc_t *d)
{
    return (d->lo & 0xFFFF) | (g_386(d) ? (d->hi & 0xFFFF0000) : 0);
}

static void read_desc_at(x86_t *c, uint32_t addr, desc_t *d)
{
    SV_BEGIN;
    d->addr = addr;
    d->lo = mem_rd32(c, addr);
    d->hi = mem_rd32(c, addr + 4);
    SV_END;
}

/* The descriptor a selector names, false beyond its table (the GDT, or the
 * LDT: none if LDTR is null)
 */
static bool read_desc(x86_t *c, uint16_t sel, desc_t *d)
{
    uint32_t base, limit;
    if (sel & 4) {
        if (c->ldtr.rlo > c->ldtr.rhi) {
            return false;
        }
        base = c->ldtr.base;
        limit = c->ldtr.rhi;
    } else {
        base = c->gdtr.base;
        limit = c->gdtr.limit;
    }
    uint32_t i = sel & 0xFFF8u;
    if (i + 7 > limit) {
        return false;
    }
    read_desc_at(c, base + i, d);
    return true;
}

static void null_seg(x86_seg_t *g, uint16_t sel)
{
    g->sel = sel;
    g->base = 0;
    g->rlo = g->wlo = 1;            /* (no offset: every access faults) */
    g->rhi = g->whi = 0;
    g->access = 0;
    g->big = false;
    seg_stale(g);
}

/* A segment register's limits from a descriptor (not marked accessed) */
static void seg_from_desc(x86_seg_t *g, uint16_t sel, const desc_t *d)
{
    const uint8_t a = d_acc(d);
    const uint32_t lim = d_limit(d);
    g->sel = sel;
    g->base = d_base(d);
    g->access = a;
    g->big = d_big(d);
    if ((a & (A_CODE | A_DOWN)) == A_DOWN) {
        /* expand-down: above the limit, up to 64 KB or 4 GB (B) */
        const uint32_t top = g->big ? 0xFFFFFFFF : 0xFFFF;
        if (lim >= top) {
            g->rlo = 1;
            g->rhi = 0;
        } else {
            g->rlo = lim + 1;
            g->rhi = top;
        }
    } else {
        g->rlo = 0;
        g->rhi = lim;
    }
    if (!(a & A_CODE) && (a & A_RW)) {
        g->wlo = g->rlo;
        g->whi = g->rhi;
    } else {
        g->wlo = 1;
        g->whi = 0;
    }
    seg_stale(g);
}

/* A segment register from its descriptor, marked accessed */
static void set_seg(x86_t *c, x86_seg_t *g, uint16_t sel, desc_t *d)
{
    if (!(d->hi & 0x100)) {
        SV_BEGIN;
        d->hi |= 0x100;
        mem_wr8(c, d->addr + 5, d_acc(d));
        SV_END;
    }
    seg_from_desc(g, sel, d);
}

/* CS, at privilege level rpl (the new CPL) */
static void set_cs(x86_t *c, uint16_t sel, desc_t *d, int rpl)
{
    set_seg(c, &c->seg[CS], (uint16_t)(SEL(sel) | rpl), d);
    c->cpl = (uint8_t)rpl;
    c->win_n = 0;
    c->resync = true;
}

/* n items of `size` bytes pushed below sp (popped from it) inside g's
 * limits, the stack's width (16 or 32 bits) wrapping the offsets
 */
static bool push_room(const x86_seg_t *g, uint32_t sp, int n, int size, uint32_t mask)
{
    for (int i = 1; i <= n; i++) {
        if (!inside((sp - (uint32_t)(i * size)) & mask, size, g->wlo, g->whi)) {
            return false;
        }
    }
    return true;
}

static bool pop_room(const x86_seg_t *g, uint32_t sp, int n, int size, uint32_t mask)
{
    for (int i = 0; i < n; i++) {
        if (!inside((sp + (uint32_t)(i * size)) & mask, size, g->rlo, g->rhi)) {
            return false;
        }
    }
    return true;
}

static inline uint32_t stack_rdw(x86_t *c, uint32_t off, int size)
{
    return size == 4 ? mem_rd32(c, c->seg[SS].base + off) : mem_rd16(c, c->seg[SS].base + off);
}

static inline void base_wrw(x86_t *c, uint32_t base, uint32_t off, uint32_t v, int size)
{
    if (size == 4) {
        mem_wr32(c, base + off, v);
    } else {
        mem_wr16(c, base + off, (uint16_t)v);
    }
}

/* A selector checked as the stack for privilege level `level` (vec: 10
 * from a TSS, 13 on a return)
 */
static void check_stack(x86_t *c, uint16_t sel, int level, int vec, desc_t *d)
{
    if (SEL(sel) == 0) {
        fault_err(c, vec, 0);
    }
    if (!read_desc(c, sel, d) || (sel & 3) != level || A_DPL(d_acc(d)) != level ||
        (d_acc(d) & (A_SEG | A_CODE | A_RW)) != (A_SEG | A_RW)) {
        fault_err(c, vec, SEL(sel));
    }
    if (!(d_acc(d) & A_PRESENT)) {
        fault_err(c, 12, SEL(sel));
    }
}

/* A code segment to transfer to (vec: 13, or 10 in a task switch) */
static void code_desc(x86_t *c, uint16_t sel, desc_t *d, int vec)
{
    if (SEL(sel) == 0) {
        fault_err(c, vec, 0);
    }
    if (!read_desc(c, sel, d) || (d_acc(d) & (A_SEG | A_CODE)) != (A_SEG | A_CODE)) {
        fault_err(c, vec, SEL(sel));
    }
}

static void present(x86_t *c, const desc_t *d, uint16_t sel)
{
    if (!(d_acc(d) & A_PRESENT)) {
        fault_err(c, 11, SEL(sel));
    }
}

/* MOV, POP, LDS... (and x86_load_seg()) in protected mode. CS: as a far
 * JMP to a code segment would load it (the BIOS's INT 15h AH=89h).
 */
static NOINLINE void pm_load_seg(x86_t *c, int s, uint16_t sel)
{
    x86_seg_t *g = &c->seg[s];
    const int rpl = sel & 3, cpl = c->cpl;
    desc_t d;
    if (SEL(sel) == 0) {
        if (s == SS || s == CS) {
            fault(c, 13);
        }
        null_seg(g, sel);
        return;
    }
    if (!read_desc(c, sel, &d)) {
        fault_err(c, 13, SEL(sel));
    }
    const uint8_t a = d_acc(&d);
    const int dpl = A_DPL(a);
    if (s == CS) {
        if ((a & (A_SEG | A_CODE)) != (A_SEG | A_CODE) ||
            ((a & A_CONFORM) ? dpl > cpl : (rpl > cpl || dpl != cpl))) {
            fault_err(c, 13, SEL(sel));
        }
        present(c, &d, sel);
        set_cs(c, sel, &d, cpl);
        return;
    }
    if (s == SS) {
        if (rpl != cpl || dpl != cpl || (a & (A_SEG | A_CODE | A_RW)) != (A_SEG | A_RW)) {
            fault_err(c, 13, SEL(sel));
        }
        if (!(a & A_PRESENT)) {
            fault_err(c, 12, SEL(sel));
        }
    } else {
        /* data, or readable code; DPL at least CPL and RPL but for conforming code */
        if (!(a & A_SEG) || (a & (A_CODE | A_RW)) == A_CODE ||
            ((a & (A_CODE | A_CONFORM)) != (A_CODE | A_CONFORM) && (rpl > dpl || cpl > dpl))) {
            fault_err(c, 13, SEL(sel));
        }
        present(c, &d, sel);
    }
    set_seg(c, g, sel, &d);
    c->clk += CK(16, 6);
}

/* x86_load_seg() between runs (the BIOS, the debugger): no faults */
static void pm_quiet_load_seg(x86_t *c, int s, uint16_t sel)
{
    desc_t d;
    if (SEL(sel) != 0 && read_desc(c, sel, &d) && (d_acc(&d) & A_SEG)) {
        if (s == CS) {
            set_cs(c, sel, &d, sel & 3);
        } else {
            set_seg(c, &c->seg[s], sel, &d);
        }
    } else {
        null_seg(&c->seg[s], sel);
    }
}

/* Returning to an outer level: data segments the new CPL may not use go */
static void null_outer(x86_t *c, int s)
{
    x86_seg_t *g = &c->seg[s];
    bool conforming = (g->access & (A_SEG | A_CODE | A_CONFORM)) == (A_SEG | A_CODE | A_CONFORM);
    if (!conforming && A_DPL(g->access) < c->cpl) {
        null_seg(g, 0);
    }
}

/* EFLAGS from POPF and IRET in protected mode: IOPL only at CPL 0, IF only
 * at CPL up to IOPL; `mask` the bits the operand has (VM: V86 mode isn't
 * there yet)
 */
static void set_pm_flags(x86_t *c, uint32_t f, uint32_t mask, int cpl)
{
    if (cpl > 0) {
        mask &= ~(uint32_t)X86_IOPL;
    }
    if (cpl > (int)IOPL(c)) {
        mask &= ~(uint32_t)IF;
    }
    set_eflags(c, f, mask & ~(uint32_t)X86_VM);
}

/* The TSS's stack for privilege level `level` */
static void tss_stack(x86_t *c, int level, uint16_t *ss, uint32_t *sp)
{
    const bool t32 = (c->tr.access & 0x08) != 0;
    const uint32_t at = t32 ? 4 + level * 8u : 2 + level * 4u;
    if (at + (t32 ? 5u : 3u) > c->tr.rhi || c->tr.rlo > c->tr.rhi) {
        fault_err(c, 10, SEL(c->tr.sel));
    }
    SV_BEGIN;
    if (t32) {
        *sp = mem_rd32(c, c->tr.base + at);
        *ss = mem_rd16(c, c->tr.base + at + 4);
    } else {
        *sp = mem_rd16(c, c->tr.base + at);
        *ss = mem_rd16(c, c->tr.base + at + 2);
    }
    SV_END;
}

static void load_ldt(x86_t *c, uint16_t sel, int vec)
{
    if (SEL(sel) == 0) {
        null_seg(&c->ldtr, sel);    /* no LDT */
        return;
    }
    desc_t d;
    if ((sel & 4) || !read_desc(c, sel, &d) || (d_acc(&d) & 0x1F) != T_LDT) {
        fault_err(c, vec, SEL(sel));
    }
    if (!(d_acc(&d) & A_PRESENT)) {
        fault_err(c, vec == 13 ? 11 : 10, SEL(sel));
    }
    c->ldtr.sel = sel;
    c->ldtr.base = d_base(&d);
    c->ldtr.rlo = 0;
    c->ldtr.rhi = d_limit(&d);
    c->ldtr.access = d_acc(&d);
}

static void set_tr(x86_t *c, uint16_t sel, const desc_t *d)
{
    c->tr.sel = sel;
    c->tr.base = d_base(d);
    c->tr.rlo = 0;
    c->tr.rhi = d_limit(d);
    c->tr.access = d_acc(d);
}

/* A data segment (ES DS FS GS) from a task switch's TSS */
static void task_data_seg(x86_t *c, int s, uint16_t sel, int cpl)
{
    if (SEL(sel) == 0) {
        null_seg(&c->seg[s], sel);
        return;
    }
    desc_t d;
    if (!read_desc(c, sel, &d) || !(d_acc(&d) & A_SEG) || (d_acc(&d) & (A_CODE | A_RW)) == A_CODE) {
        fault_err(c, 10, SEL(sel));
    }
    const int dpl = A_DPL(d_acc(&d));
    if ((d_acc(&d) & (A_CODE | A_CONFORM)) != (A_CODE | A_CONFORM) && ((sel & 3) > dpl || cpl > dpl)) {
        fault_err(c, 10, SEL(sel));
    }
    present(c, &d, sel);
    set_seg(c, &c->seg[s], sel, &d);
}

/* A task switch to the TSS sel describes (JMP, CALL, IRET, an interrupt):
 * the state into the current TSS (EIP: c->eip), in its format, then the
 * new one's, in its. Faults after the new registers are in are the new
 * task's.
 */
static NOINLINE void task_switch(x86_t *c, uint16_t sel, desc_t *d, int kind)
{
    c->sv = 1;                      /* (the TSSs; deliver_fault() puts it back) */
    const int type = d_acc(d) & 0x1F;
    const bool n32 = type == T_TSS32 || type == T_TSS32_BUSY;
    const bool busy_ok = type == T_TSS16_BUSY || type == T_TSS32_BUSY;
    const bool free_ok = type == T_TSS16 || type == T_TSS32;
    if ((sel & 4) || (kind == SW_IRET ? !busy_ok : !free_ok)) {
        fault_err(c, kind == SW_IRET ? 10 : 13, SEL(sel));
    }
    present(c, d, sel);
    if (d_limit(d) < (n32 ? 0x67u : 0x2Bu)) {
        fault_err(c, 10, SEL(sel));
    }
    const bool o32 = (c->tr.access & 0x08) != 0;
    if (c->tr.rlo > c->tr.rhi || c->tr.rhi < (o32 ? 0x5Fu : 0x29u)) {
        fault_err(c, 10, SEL(c->tr.sel));       /* the current TSS can't hold the state */
    }
    const uint32_t ob = c->tr.base, nb = d_base(d);
    uint32_t fl = x386_get_eflags(c) & ~(uint32_t)X86_RF;
    if (kind == SW_IRET) {
        fl &= ~(uint32_t)X86_NT;
    }
    if (o32) {
        mem_wr32(c, ob + 0x20, c->eip);
        mem_wr32(c, ob + 0x24, fl);
        for (int i = 0; i < 8; i++) {
            mem_wr32(c, ob + 0x28 + 4u * i, R32(i));
        }
        for (int s = 0; s < 6; s++) {
            mem_wr16(c, ob + 0x48 + 4u * s, c->seg[s].sel);
        }
    } else {
        mem_wr16(c, ob + 0x0E, (uint16_t)c->eip);
        mem_wr16(c, ob + 0x10, (uint16_t)fl);
        for (int i = 0; i < 8; i++) {
            mem_wr16(c, ob + 0x12 + 2u * i, R16(i));
        }
        for (int s = 0; s < 4; s++) {
            mem_wr16(c, ob + 0x22 + 2u * s, c->seg[s].sel);
        }
    }
    if (kind == SW_JMP || kind == SW_IRET) {
        desc_t od;
        if (read_desc(c, c->tr.sel, &od)) {
            mem_wr8(c, od.addr + 5, (uint8_t)(d_acc(&od) & ~0x02));  /* not busy */
        }
    }
    if (kind == SW_CALL || kind == SW_INT) {
        mem_wr16(c, nb, c->tr.sel);                 /* the back link */
    }
    if (kind != SW_IRET) {
        d->hi |= 0x0200;
        mem_wr8(c, d->addr + 5, d_acc(d));          /* busy */
    }
    set_tr(c, sel, d);
    c->cr0 |= X86_CR0_TS;

    /* The new task */
    uint32_t nfl, nip;
    uint16_t sels[6] = { 0 }, ldt;
    if (n32) {
        uint32_t cr3 = mem_rd32(c, nb + 0x1C);
        if (PG(c) && cr3 != c->cr3) {
            c->cr3 = cr3;
            tlb_flush(c);
        } else {
            c->cr3 = cr3;
        }
        nip = mem_rd32(c, nb + 0x20);
        nfl = mem_rd32(c, nb + 0x24);
        for (int i = 0; i < 8; i++) {
            R32(i) = mem_rd32(c, nb + 0x28 + 4u * i);
        }
        for (int s = 0; s < 6; s++) {
            sels[s] = mem_rd16(c, nb + 0x48 + 4u * s);
        }
        ldt = mem_rd16(c, nb + 0x60);
    } else {
        nip = mem_rd16(c, nb + 0x0E);
        nfl = mem_rd16(c, nb + 0x10);
        for (int i = 0; i < 8; i++) {
            R16(i) = mem_rd16(c, nb + 0x12 + 2u * i);
        }
        for (int s = 0; s < 4; s++) {
            sels[s] = mem_rd16(c, nb + 0x22 + 2u * s);
        }
        ldt = mem_rd16(c, nb + 0x2A);
    }
    if (kind == SW_CALL || kind == SW_INT) {
        nfl |= X86_NT;
    }
    c->eflags = 0x0002;
    set_eflags(c, nfl, (n32 ? 0x00037FD5u | c->eflags_ext : 0x7FD5u));
    set_ip(c, nip);
    c->eip0 = c->eip;
    c->esp0 = ESP;
    for (int s = 0; s < 6; s++) {
        c->seg[s].sel = sels[s];
    }
    load_ldt(c, ldt, 10);
    if (VM86(c)) {                  /* a V86 task: its segments V86's, CPL 3 */
        for (int s = 0; s < 6; s++) {
            v86_seg(c, s, sels[s]);
        }
        c->cpl = 3;
        c->sv = 0;
        return;
    }
    desc_t cd;
    code_desc(c, sels[CS], &cd, 10);
    const int rpl = sels[CS] & 3, dpl = A_DPL(d_acc(&cd));
    if ((d_acc(&cd) & A_CONFORM) ? dpl > rpl : dpl != rpl) {
        fault_err(c, 10, SEL(sels[CS]));
    }
    present(c, &cd, sels[CS]);
    set_cs(c, sels[CS], &cd, rpl);
    desc_t sd;
    check_stack(c, sels[SS], rpl, 10, &sd);
    set_seg(c, &c->seg[SS], sels[SS], &sd);
    task_data_seg(c, ES, sels[ES], rpl);
    task_data_seg(c, DS, sels[DS], rpl);
    task_data_seg(c, FS, sels[FS], rpl);
    task_data_seg(c, GS, sels[GS], rpl);
    c->sv = 0;
    if (c->eip > c->seg[CS].rhi) {
        fault(c, 13);
    }
}

/* A task gate's (or a TSS descriptor's) task, for JMP, CALL and interrupts */
static void task_gate(x86_t *c, const desc_t *gate, int kind)
{
    uint16_t sel = g_sel(gate);
    desc_t d;
    if ((sel & 4) || !read_desc(c, sel, &d)) {
        fault_err(c, 13, SEL(sel));
    }
    task_switch(c, sel, &d, kind);
}

/* JMP far and CALL far in protected mode: to a code segment, through a
 * call gate, or to a task. `call`: CS and the return EIP (`ret`) pushed,
 * in the operand's size (a gate's: its own).
 */
static NOINLINE void pm_far(x86_t *c, uint16_t sel, uint32_t off, bool call, uint32_t ret, bool o32)
{
    const int cpl = c->cpl, rpl = sel & 3;
    desc_t d;
    if (SEL(sel) == 0) {
        fault(c, 13);
    }
    if (!read_desc(c, sel, &d)) {
        fault_err(c, 13, SEL(sel));
    }
    const uint8_t a = d_acc(&d);
    const int dpl = A_DPL(a);
    x86_seg_t *ss = &c->seg[SS];
    const uint32_t mask = sp_mask(c);
    if (a & A_SEG) {
        if (!(a & A_CODE) || ((a & A_CONFORM) ? dpl > cpl : (rpl > cpl || dpl != cpl))) {
            fault_err(c, 13, SEL(sel));
        }
        present(c, &d, sel);
        const int size = o32 ? 4 : 2;
        if (call && !push_room(ss, sp_get(c), 2, size, mask)) {
            fault(c, 12);
        }
        if (off > d_limit(&d)) {
            fault(c, 13);
        }
        if (call) {
            uint32_t sp = sp_get(c);
            base_wrw(c, ss->base, (sp - size) & mask, c->seg[CS].sel, size);
            base_wrw(c, ss->base, (sp - 2 * size) & mask, ret, size);
            sp_set(c, (sp - 2 * size) & mask);
        }
        set_cs(c, sel, &d, cpl);
        set_ip(c, off);
        c->clk += CK(call ? 34 : 27, 2);
        return;
    }
    const int type = a & 0x1F;
    if (type != T_CALL16 && type != T_CALL32 && type != T_TASK && type != T_TSS16 && type != T_TSS32) {
        fault_err(c, 13, SEL(sel));
    }
    if (dpl < cpl || dpl < rpl) {
        fault_err(c, 13, SEL(sel));
    }
    present(c, &d, sel);
    if (type == T_TASK || type == T_TSS16 || type == T_TSS32) {
        c->eip = ret;
        if (type == T_TASK) {
            task_gate(c, &d, call ? SW_CALL : SW_JMP);
        } else {
            task_switch(c, sel, &d, call ? SW_CALL : SW_JMP);
        }
        c->clk += CK(300, 200);
        return;
    }
    /* The call gate's code segment */
    const uint16_t tsel = g_sel(&d);
    const uint32_t toff = g_off(&d);
    const int size = g_386(&d) ? 4 : 2;
    desc_t t;
    code_desc(c, tsel, &t, 13);
    const int tdpl = A_DPL(d_acc(&t));
    const bool conforming = d_acc(&t) & A_CONFORM;
    if (call ? tdpl > cpl : (conforming ? tdpl > cpl : tdpl != cpl)) {
        fault_err(c, 13, SEL(tsel));
    }
    present(c, &t, tsel);
    if (!call || conforming || tdpl == cpl) {
        if (call && !push_room(ss, sp_get(c), 2, size, mask)) {
            fault(c, 12);
        }
        if (toff > d_limit(&t)) {
            fault(c, 13);
        }
        if (call) {
            uint32_t sp = sp_get(c);
            base_wrw(c, ss->base, (sp - size) & mask, c->seg[CS].sel, size);
            base_wrw(c, ss->base, (sp - 2 * size) & mask, ret, size);
            sp_set(c, (sp - 2 * size) & mask);
        }
        set_cs(c, tsel, &t, cpl);
        set_ip(c, toff);
        c->clk += CK(call ? 52 : 45, 17);
        return;
    }
    /* To a more privileged level: its stack from the TSS, the parameters
     * (the gate's count, in its units) copied over
     */
    uint16_t nss;
    uint32_t nsp;
    tss_stack(c, tdpl, &nss, &nsp);
    desc_t sd;
    check_stack(c, nss, tdpl, 10, &sd);
    const int count = d.hi & 0x1F;
    x86_seg_t ns;
    seg_from_desc(&ns, nss, &sd);
    const uint32_t nmask = ns.big ? 0xFFFFFFFF : 0xFFFF;
    if (!push_room(&ns, nsp, 4 + count, size, nmask)) {
        fault_err(c, 12, SEL(nss));
    }
    const uint32_t osp = sp_get(c);
    if (!pop_room(ss, osp, count, size, mask)) {
        fault(c, 12);
    }
    if (toff > d_limit(&t)) {
        fault(c, 13);
    }
    uint32_t params[32];
    for (int i = 0; i < count; i++) {
        params[i] = stack_rdw(c, (osp + (uint32_t)(i * size)) & mask, size);
    }
    const uint16_t oss = ss->sel, ocs = c->seg[CS].sel;
    const uint32_t nb = ns.base;
    uint32_t p = nsp;
    c->sv = 1;                      /* (the inner stack) */
    p = (p - size) & nmask; base_wrw(c, nb, p, oss, size);
    p = (p - size) & nmask; base_wrw(c, nb, p, osp, size);
    for (int i = count - 1; i >= 0; i--) {
        p = (p - size) & nmask;
        base_wrw(c, nb, p, params[i], size);
    }
    p = (p - size) & nmask; base_wrw(c, nb, p, ocs, size);
    p = (p - size) & nmask; base_wrw(c, nb, p, ret, size);
    c->sv = 0;
    set_seg(c, ss, nss, &sd);
    sp_set(c, p);
    set_cs(c, tsel, &t, tdpl);
    set_ip(c, toff);
    c->clk += CK(86 + 4 * count, 51 + 4 * count);
}

/* The return CS checked (RETF, IRET): its descriptor */
static void return_cs(x86_t *c, uint16_t csel, desc_t *d)
{
    code_desc(c, csel, d, 13);
    const int rpl = csel & 3, dpl = A_DPL(d_acc(d));
    if (rpl < c->cpl || ((d_acc(d) & A_CONFORM) ? dpl > rpl : dpl != rpl)) {
        fault_err(c, 13, SEL(csel));
    }
    present(c, d, csel);
}

/* RETF n and IRET in protected mode, in the operand's size */
static NOINLINE void pm_return(x86_t *c, uint16_t imm, bool iret, bool o32)
{
    x86_seg_t *ss = &c->seg[SS];
    if (iret && (c->eflags & X86_NT)) {
        /* Back to the task that called this one */
        uint16_t link = mem_rd16(c, c->tr.base);
        desc_t d;
        if ((link & 4) || !read_desc(c, link, &d)) {
            fault_err(c, 10, SEL(link));
        }
        task_switch(c, link, &d, SW_IRET);
        c->clk += CK(300, 200);
        return;
    }
    const int size = o32 ? 4 : 2, n = iret ? 3 : 2;
    const uint32_t mask = sp_mask(c), sp = sp_get(c);
    if (!pop_room(ss, sp, n, size, mask)) {
        fault(c, 12);
    }
    uint32_t ip = stack_rdw(c, sp, size);
    const uint16_t csel = (uint16_t)stack_rdw(c, (sp + size) & mask, size);
    const uint32_t fl = iret ? stack_rdw(c, (sp + 2 * size) & mask, size) : 0;
    if (iret && o32 && c->cpl == 0 && (fl & X86_VM)) {
        /* To V86 mode: ESP, SS, ES, DS, FS, GS after EFLAGS */
        if (!pop_room(ss, sp, 9, 4, mask)) {
            fault(c, 12);
        }
        uint32_t v[6];
        for (int i = 0; i < 6; i++) {
            v[i] = stack_rdw(c, (sp + 12 + 4u * i) & mask, 4);
        }
        set_eflags(c, fl, 0x00037FD5 | c->eflags_ext);
        v86_seg(c, CS, csel);
        v86_seg(c, SS, (uint16_t)v[1]);
        v86_seg(c, ES, (uint16_t)v[2]);
        v86_seg(c, DS, (uint16_t)v[3]);
        v86_seg(c, FS, (uint16_t)v[4]);
        v86_seg(c, GS, (uint16_t)v[5]);
        c->cpl = 3;
        ESP = v[0];
        set_ip(c, ip & 0xFFFF);
        c->clk += CK(60, 21);
        return;
    }
    desc_t d;
    return_cs(c, csel, &d);
    const int cpl = c->cpl, rpl = csel & 3;
    const uint32_t fmask = o32 ? 0x00017FD5u | c->eflags_ext : 0x7FD5u;
    if (rpl == cpl) {
        if (ip > d_limit(&d)) {
            fault(c, 13);
        }
        sp_set(c, (sp + (uint32_t)(n * size) + imm) & mask);
        set_cs(c, csel, &d, rpl);
        set_ip(c, ip);
        if (iret) {
            set_pm_flags(c, fl, fmask, cpl);
        }
        c->clk += CK(iret ? 38 : 32, 5);
        return;
    }
    /* To an outer level: its SS:ESP from the stack too */
    const uint32_t at = (sp + (uint32_t)(n * size) + imm) & mask;
    if (!pop_room(ss, at, 2, size, mask)) {
        fault(c, 12);
    }
    const uint32_t nsp = stack_rdw(c, at, size);
    const uint16_t nss = (uint16_t)stack_rdw(c, (at + size) & mask, size);
    desc_t sd;
    check_stack(c, nss, rpl, 13, &sd);
    if (ip > d_limit(&d)) {
        fault(c, 13);
    }
    if (iret) {
        set_pm_flags(c, fl, fmask, cpl);
    }
    set_cs(c, csel, &d, rpl);
    set_seg(c, ss, nss, &sd);
    sp_set(c, ss->big ? nsp + (iret ? 0 : imm) : (uint16_t)(nsp + (iret ? 0 : imm)));
    set_ip(c, ip);
    null_outer(c, ES);
    null_outer(c, DS);
    null_outer(c, FS);
    null_outer(c, GS);
    c->clk += CK(68, 20);
}

/* An interrupt in protected mode, through the IDT's gate: software ones
 * (INT n, INT 3, INTO) check the gate's DPL; exceptions may push an error
 * code. The return EIP is c->eip; what's pushed is the gate's size.
 */
static NOINLINE void pm_interrupt(x86_t *c, uint8_t n, bool soft, bool has_error, uint16_t error)
{
    const uint16_t idt_err = (uint16_t)(n * 8 + 2);
    if (n * 8u + 7 > c->idtr.limit) {
        fault_err(c, 13, idt_err);
    }
    desc_t g;
    read_desc_at(c, c->idtr.base + n * 8u, &g);
    const int type = d_acc(&g) & 0x1F, cpl = c->cpl;
    if (type != T_TASK && type != T_INT16 && type != T_TRAP16 && type != T_INT32 && type != T_TRAP32) {
        fault_err(c, 13, idt_err);
    }
    if (soft && A_DPL(d_acc(&g)) < cpl) {
        fault_err(c, 13, idt_err);
    }
    if (!(d_acc(&g) & A_PRESENT)) {
        fault_err(c, 11, idt_err);
    }
    if (type == T_TASK) {
        task_gate(c, &g, SW_INT);
        if (has_error) {
            push(c, error, (c->tr.access & 0x08) != 0);
        }
        c->clk += CK(300, 200);
        return;
    }
    const uint16_t tsel = g_sel(&g);
    const uint32_t toff = g_off(&g);
    const int size = g_386(&g) ? 4 : 2;
    const bool v86 = VM86(c) != 0;
    desc_t t;
    code_desc(c, tsel, &t, 13);
    const int tdpl = A_DPL(d_acc(&t));
    if (tdpl > cpl || (v86 && (tdpl != 0 || (d_acc(&t) & A_CONFORM) || size != 4))) {
        fault_err(c, 13, SEL(tsel));    /* (V86: a ring 0 code segment through a 386 gate) */
    }
    present(c, &t, tsel);
    const uint32_t fl = x386_get_eflags(c);
    const int items = 3 + (has_error ? 1 : 0);
    x86_seg_t *ss = &c->seg[SS];
    if ((d_acc(&t) & A_CONFORM) || tdpl == cpl) {
        const uint32_t mask = sp_mask(c), sp = sp_get(c);
        if (!push_room(ss, sp, items, size, mask)) {
            fault(c, 12);
        }
        if (toff > d_limit(&t)) {
            fault(c, 13);
        }
        uint32_t p = sp;
        p = (p - size) & mask; base_wrw(c, ss->base, p, fl, size);
        p = (p - size) & mask; base_wrw(c, ss->base, p, c->seg[CS].sel, size);
        p = (p - size) & mask; base_wrw(c, ss->base, p, c->eip, size);
        if (has_error) {
            p = (p - size) & mask;
            base_wrw(c, ss->base, p, error, size);
        }
        sp_set(c, p);
        set_cs(c, tsel, &t, cpl);
        c->clk += CK(59, 44);
    } else {
        uint16_t nss;
        uint32_t nsp;
        tss_stack(c, tdpl, &nss, &nsp);
        desc_t sd;
        check_stack(c, nss, tdpl, 10, &sd);
        x86_seg_t ns;
        seg_from_desc(&ns, nss, &sd);
        const uint32_t nmask = ns.big ? 0xFFFFFFFF : 0xFFFF;
        if (!push_room(&ns, nsp, items + 2 + (v86 ? 4 : 0), size, nmask)) {
            fault_err(c, 12, SEL(nss));
        }
        if (toff > d_limit(&t)) {
            fault(c, 13);
        }
        const uint32_t nb = ns.base;
        uint32_t p = nsp;
        c->sv = 1;                  /* (the inner stack) */
        if (v86) {                  /* GS FS DS ES first */
            p = (p - 4) & nmask; base_wrw(c, nb, p, c->seg[GS].sel, 4);
            p = (p - 4) & nmask; base_wrw(c, nb, p, c->seg[FS].sel, 4);
            p = (p - 4) & nmask; base_wrw(c, nb, p, c->seg[DS].sel, 4);
            p = (p - 4) & nmask; base_wrw(c, nb, p, c->seg[ES].sel, 4);
        }
        p = (p - size) & nmask; base_wrw(c, nb, p, ss->sel, size);
        p = (p - size) & nmask; base_wrw(c, nb, p, ESP & sp_mask(c), size);
        p = (p - size) & nmask; base_wrw(c, nb, p, fl, size);
        p = (p - size) & nmask; base_wrw(c, nb, p, c->seg[CS].sel, size);
        p = (p - size) & nmask; base_wrw(c, nb, p, c->eip, size);
        if (has_error) {
            p = (p - size) & nmask;
            base_wrw(c, nb, p, error, size);
        }
        c->sv = 0;
        set_seg(c, ss, nss, &sd);
        sp_set(c, p);
        set_cs(c, tsel, &t, tdpl);
        if (v86) {
            null_seg(&c->seg[ES], 0);
            null_seg(&c->seg[DS], 0);
            null_seg(&c->seg[FS], 0);
            null_seg(&c->seg[GS], 0);
        }
        c->clk += CK(99, v86 ? 82 : 71);
    }
    c->eflags &= ~(uint32_t)(TF | X86_NT | X86_RF | X86_VM);
    if (type == T_INT16 || type == T_INT32) {
        c->eflags &= ~(uint32_t)IF;
    }
    set_ip(c, toff);
}

/* I/O in protected mode with CPL above IOPL: the 386 TSS's bitmap allows
 * the port's bytes, or #GP
 */
static NOINLINE void io_check_slow(x86_t *c, uint16_t port, int bytes)
{
    const int type = c->tr.access & 0x1F;
    if ((type != T_TSS32 && type != T_TSS32_BUSY) || c->tr.rhi < 0x67) {
        fault(c, 13);
    }
    c->sv = 1;
    const uint32_t base = mem_rd16(c, c->tr.base + 0x66);
    const uint32_t at = base + port / 8u;
    if (at + 1 > c->tr.rhi) {
        fault(c, 13);
    }
    const uint32_t bits = mem_rd16(c, c->tr.base + at);
    c->sv = 0;
    if (bits & (((1u << bytes) - 1) << (port & 7))) {
        fault(c, 13);
    }
}

#define IO_CHECK(c, port, bytes) \
    do { if (UNLIKELY(PE(c)) && ((c)->cpl > IOPL(c) || VM86(c))) io_check_slow(c, port, bytes); } while (0)

/* V86: PUSHF, POPF, INT n, IRET with IOPL below 3 */
static INLINE void v86_iopl(x86_t *c)
{
    if (UNLIKELY(VM86(c)) && IOPL(c) < 3) {
        fault(c, 13);
    }
}

/* CLI, STI: CPL up to IOPL */
static INLINE void iopl_check(x86_t *c)
{
    if (UNLIKELY(PE(c)) && c->cpl > IOPL(c)) {
        fault(c, 13);
    }
}

/* The system instructions: CPL 0 in protected mode */
static INLINE void cpl0(x86_t *c)
{
    if (UNLIKELY(PE(c)) && c->cpl != 0) {
        fault(c, 13);
    }
}

/* LAR, LSL, VERR, VERW: the descriptor if the selector may see it (ZF) */
static bool visible(x86_t *c, uint16_t sel, desc_t *d, int which)
{
    if (SEL(sel) == 0 || !read_desc(c, sel, d)) {
        return false;
    }
    const uint8_t a = d_acc(d);
    if (a & A_SEG) {
        bool conforming = (a & (A_CODE | A_CONFORM)) == (A_CODE | A_CONFORM);
        if (!conforming && (A_DPL(a) < c->cpl || A_DPL(a) < (sel & 3))) {
            return false;
        }
        switch (which) {
        case 2: return !(a & A_CODE) || (a & A_RW);                 /* VERR */
        case 3: return !(a & A_CODE) && (a & A_RW);                 /* VERW */
        default: return true;
        }
    }
    if (which >= 2 || A_DPL(a) < c->cpl || A_DPL(a) < (sel & 3)) {
        return false;
    }
    switch (a & 0x1F) {
    case T_TSS16: case T_LDT: case T_TSS16_BUSY: case T_TSS32: case T_TSS32_BUSY:
        return true;                                                /* LAR, LSL */
    case T_CALL16: case T_TASK: case T_CALL32:
        return which == 0;                                          /* LAR */
    default:
        return false;
    }
}

static void ltr(x86_t *c, uint16_t sel)
{
    desc_t d;
    if (SEL(sel) == 0) {
        fault(c, 13);
    }
    if ((sel & 4) || !read_desc(c, sel, &d) || ((d_acc(&d) & 0x1F) != T_TSS16 && (d_acc(&d) & 0x1F) != T_TSS32)) {
        fault_err(c, 13, SEL(sel));
    }
    present(c, &d, sel);
    d.hi |= 0x0200;                 /* busy */
    SV_BEGIN;
    mem_wr8(c, d.addr + 5, d_acc(&d));
    SV_END;
    set_tr(c, sel, &d);
}

/* Far transfers in either mode */
static void far_jump(x86_t *c, code_t *q, uint16_t cs, uint32_t ip, bool o32)
{
    if (PE(c) && !VM86(c)) {
        sync(c, q);
        pm_far(c, cs, ip, false, c->eip, o32);
        return;
    }
    const x86_seg_t *g = &c->seg[CS];
    if (UNLIKELY(ip > g->rhi || ip < g->rlo)) {
        fault(c, 13);               /* (CS as it was in the frame) */
    }
    real_seg(c, CS, cs);
    jump(c, q, ip);
}

static void far_call(x86_t *c, code_t *q, uint16_t cs, uint32_t ip, bool o32)
{
    sync(c, q);
    if (PE(c) && !VM86(c)) {
        pm_far(c, cs, ip, true, c->eip, o32);
        return;
    }
    const x86_seg_t *g = &c->seg[CS];
    if (UNLIKELY(ip > g->rhi || ip < g->rlo)) {
        fault(c, 13);
    }
    const uint16_t ocs = c->seg[CS].sel;
    const uint32_t oip = c->eip;
    push(c, ocs, o32);
    push(c, oip, o32);
    real_seg(c, CS, cs);
    jump(c, q, ip);
}

/* Interrupt n: real mode's FLAGS, CS and IP (16 bits each) on the stack,
 * IF, TF and RF off, the vector from IDTR's table (beyond its limit:
 * interrupt 8, and then a shutdown); protected mode's through the IDT
 */
static NOINLINE void interrupt(x86_t *c, uint8_t n)
{
    if (PE(c)) {
        pm_interrupt(c, n, false, false, 0);
        return;
    }
    if (c->in_run && n * 4u + 3 > c->idtr.limit) {
        fault(c, 8);
    }
    /* The vector first (the frame may overwrite it), then the pushes */
    uint32_t v = c->idtr.base + n * 4u;
    uint16_t ip = mem_rd16(c, v), cs = mem_rd16(c, v + 2);
    push16(c, (uint16_t)get_eflags(c));
    push16(c, c->seg[CS].sel);
    push16(c, (uint16_t)c->eip);
    c->eflags &= ~(uint32_t)(IF | TF | X86_RF);
    real_seg(c, CS, cs);
    set_ip(c, ip);
}

/* An interrupt's clocks (Intel's INT n): real mode's own, a protected-mode
 * gate's 59, from V86 mode 119 (read before it: the handler's mode differs);
 * the 486's protected mode counted by the gate's kind in pm_interrupt()
 */
static uint32_t int_clk(const x86_t *c, uint32_t real)
{
    return !PE(c) ? real : c->i486 ? 0 : VM86(c) ? 119 : 59;  /* (the 486's: pm_interrupt()'s) */
}

/* INT n, INT 3, INTO: protected mode checks the gate's DPL */
static NOINLINE void soft_interrupt(x86_t *c, uint8_t n)
{
    if (PE(c)) {
        pm_interrupt(c, n, true, false, 0);
        return;
    }
    interrupt(c, n);
}

void x386_interrupt(x86_t *c, uint8_t n)
{
    if (VM86(c)) {
        /* (from the BIOS's trap in V86: the vector through the IVT, as a
         * V86 monitor reflects an interrupt)
         */
        uint16_t ip = mem_rd16(c, n * 4u), cs = mem_rd16(c, n * 4u + 2);
        push16(c, (uint16_t)get_eflags(c));
        push16(c, c->seg[CS].sel);
        push16(c, (uint16_t)c->eip);
        c->eflags &= ~(uint32_t)(IF | TF | X86_RF);
        real_seg(c, CS, cs);
        set_ip(c, ip);
        return;
    }
    interrupt(c, n);
}

/* ---- String instructions ---- */

static inline bool interrupt_due(const x86_t *c)
{
    return c->nmi || (c->intr && (c->eflags & IF));
}

/* MOVS CMPS STOS LODS SCAS INS OUTS, one element (width w) at a time;
 * with a repeat until the count runs out (or the condition fails), or the
 * run's time is up or an interrupt is due: then EIP back to the
 * instruction (its prefixes), which goes on from where it stopped.
 */
/* An I/O instruction's clocks: real mode's, protected mode's with CPL at
 * most IOPL, and with the bitmap deciding (V86 always)
 */
static uint32_t io_clk(const x86_t *c, uint32_t real, uint32_t pm, uint32_t trap)
{
    if (!PE(c)) {
        return real;
    }
    return VM86(c) || c->cpl > ((c->eflags >> 12) & 3) ? trap : pm;
}

static NOINLINE void string_op(x86_t *c, uint8_t op, int rep, int so, int w, bool a32)
{
    const int src = so >= 0 ? so : DS;
    const uint32_t amask = a32 ? 0xFFFFFFFF : 0xFFFF;
    const int step = (c->eflags & DF) ? -(1 << w) : (1 << w);
#define SIDX    (a32 ? ESI : (uint32_t)R16(6))
#define DIDX    (a32 ? EDI : (uint32_t)R16(7))
#define SI_ADV  do { if (a32) ESI += step; else R16(6) = (uint16_t)(R16(6) + step); } while (0)
#define DI_ADV  do { if (a32) EDI += step; else R16(7) = (uint16_t)(R16(7) + step); } while (0)
#define COUNT   (a32 ? ECX : (uint32_t)CX)
#define COUNT_DEC do { if (a32) ECX--; else CX--; } while (0)
    (void)amask;
    /* Intel's clocks: alone; repeated, a start and each round (MOVS CMPS
     * STOS LODS SCAS INS OUTS); the 386's, the 486's (its INS and OUTS in
     * protected mode below)
     */
    static const uint8_t once_t[2][7] = { { 7, 10, 4, 5, 7, 15, 14 }, { 7, 8, 5, 5, 6, 17, 17 } },
                         start_t[2][7] = { { 7, 5, 5, 5, 5, 13, 12 }, { 12, 7, 7, 7, 7, 16, 17 } },
                         round_t[2][7] = { { 4, 9, 5, 6, 8, 6, 5 }, { 3, 7, 4, 4, 5, 8, 5 } };
    const uint8_t *once = once_t[c->i486], *start = start_t[c->i486], *round = round_t[c->i486];
    int k;
    switch (op & 0xFE) {
    case 0xA4: k = 0; break;
    case 0xA6: k = 1; break;
    case 0xAA: k = 2; break;
    case 0xAC: k = 3; break;
    case 0xAE: k = 4; break;
    case 0x6C: k = 5; break;
    default: k = 6; break;
    }
    uint32_t alone = once[k], each = round[k];
    if (k >= 5) {                   /* INS, OUTS: as IN and OUT go */
        alone = c->i486 ? io_clk(c, 17, 10, 32) : io_clk(c, once[k], once[k] - 6, once[k] + 14);
    }
    if (rep) {
        c->clk += k < 5 ? start[k] : !c->i486 ? io_clk(c, start[k], start[k] - 6, start[k] + 14) :
                  k == 5 ? io_clk(c, 16, 10, 30) : io_clk(c, 17, 11, 31);
    }
    for (;;) {
        if (rep && COUNT == 0) {
            break;
        }
        switch (op) {
        case 0xA4: case 0xA5:       /* MOVS */
            wrw(c, ES, DIDX, rdw(c, src, SIDX, w), w);
            SI_ADV;
            DI_ADV;
            break;
        case 0xA6: case 0xA7: {     /* CMPS */
            uint32_t a = rdw(c, src, SIDX, w), b = rdw(c, ES, DIDX, w);
            alu(c, 7, a, b, w);
            SI_ADV;
            DI_ADV;
            break;
        }
        case 0xAA: case 0xAB:       /* STOS */
            wrw(c, ES, DIDX, reg_get(c, 0, w), w);
            DI_ADV;
            break;
        case 0xAC: case 0xAD:       /* LODS */
            reg_set(c, 0, rdw(c, src, SIDX, w), w);
            SI_ADV;
            break;
        case 0xAE: case 0xAF:       /* SCAS */
            alu(c, 7, reg_get(c, 0, w), rdw(c, ES, DIDX, w), w);
            DI_ADV;
            break;
        case 0x6C: case 0x6D: {     /* INS: the write's faults before the read */
            uint32_t d = DIDX;
            wrw(c, ES, d, rdw(c, ES, d, w), w);
            wrw(c, ES, d, in_w(c, DX, w), w);
            DI_ADV;
            break;
        }
        default:                    /* OUTS */
            out_w(c, DX, rdw(c, src, SIDX, w), w);
            SI_ADV;
            break;
        }
        c->clk += rep ? each : alone;
        if (!rep) {
            return;
        }
        COUNT_DEC;
        if ((op & 0xF6) == 0xA6 && get_zf(c) != (rep == 0xF3)) {
            return;                 /* REPE/REPNE: the condition failed */
        }
        if (COUNT == 0) {
            return;
        }
        if (!c->single && (c->clk >= c->budget || interrupt_due(c))) {
            set_ip(c, c->eip0);     /* (goes on later) */
            return;
        }
    }
#undef SIDX
#undef DIDX
#undef SI_ADV
#undef DI_ADV
#undef COUNT
#undef COUNT_DEC
}

/* ---- Bit tests ---- */

/* BT BTS BTR BTC (op 4-7 as group 8's reg): a register's bit, or memory's
 * at a signed bit offset from the operand (register forms only; the
 * immediate's is taken modulo the width)
 */
static void bit_op(x86_t *c, const modrm_t *m, int op, uint32_t bit, bool imm, int w, bool a32)
{
    const int bits = 8 << w;
    uint32_t v;
    bool on;
    materialize(c);
    if (m->mod == 3) {
        bit &= bits - 1;
        v = reg_get(c, m->rm, w);
        on = (v >> bit) & 1;
        switch (op) {
        case 5: v |= 1u << bit; break;
        case 6: v &= ~(1u << bit); break;
        case 7: v ^= 1u << bit; break;
        }
        if (op != 4) {
            reg_set(c, m->rm, v, w);
        }
    } else {
        uint32_t off = m->off;
        if (imm) {
            bit &= bits - 1;
        } else {
            int32_t sbit = w == 1 ? (int32_t)(int16_t)bit : (int32_t)bit;
            off += (uint32_t)((sbit >> (w == 1 ? 4 : 5)) * (bits / 8));
            if (!a32) {
                off &= 0xFFFF;
            }
            bit = (uint32_t)sbit & (bits - 1);
        }
        v = rdw(c, m->seg, off, w);
        on = (v >> bit) & 1;
        switch (op) {
        case 5: v |= 1u << bit; break;
        case 6: v &= ~(1u << bit); break;
        case 7: v ^= 1u << bit; break;
        }
        if (op != 4) {
            wrw(c, m->seg, off, v, w);
        }
    }
    c->eflags = (c->eflags & ~CF) | (on ? CF : 0);
}

/* ---- Control registers ---- */

static void set_cr0(x86_t *c, uint32_t v)
{
    const uint32_t was = c->cr0;
    if (c->i486) {
        /* PE MP EM TS NE WP AM NW CD PG, ET always set; PG without PE or
         * NW without CD: #GP(0)
         */
        if (((v & X86_CR0_PG) && !(v & X86_CR0_PE)) || ((v & X86_CR0_NW) && !(v & X86_CR0_CD))) {
            fault_err(c, 13, 0);
        }
        c->cr0 = (v & 0xE005002Fu) | X86_CR0_ET;
        if ((was ^ c->cr0) & X86_CR0_AM) {
            ac_update(c);
        }
    } else {
        /* PE MP EM TS ET and PG; the reserved bits as they read */
        c->cr0 = (c->cr0 & 0x7FFFFFE0) | (v & 0x8000001F);
    }
    if (!(c->cr0 & X86_CR0_PE)) {
        c->cpl = 0;                 /* real mode again: the segments keep their caches */
    }
    if ((was ^ c->cr0) & (X86_CR0_PE | X86_CR0_PG)) {
        for (int s = 0; s < 6; s++) {
            seg_stale(&c->seg[s]);  /* (real mode: limits only; paging: no windows) */
        }
        tlb_flush(c);
    }
    c->win_n = 0;
    c->resync = true;
}

/* ---- The instruction ---- */

/* The FPU's instructions that don't wait for it (FNINIT, FNCLEX, FNSTSW,
 * FNSTCW, FNSTENV, FNSAVE, FNENI, FNDISI, FSETPM): no #MF before them
 */
static bool fpu_waits(uint8_t op, const modrm_t *m)
{
    if (m->mod == 3) {
        return !((op == 0xDB || op == 0xDF) && m->reg == 4);
    }
    return !((op == 0xD9 || op == 0xDD) && m->reg >= 6);
}

/* The 486's FPU clocks (Intel's i486 tables, a range's typical middle;
 * a memory operand from the cache)
 */
static int fpu486_clocks(const x86_t *c, uint8_t op, const modrm_t *m)
{
    static const uint8_t arith[8] = { 10, 16, 4, 4, 10, 10, 73, 73 };  /* FADD FMUL FCOM FCOMP FSUB FSUBR FDIV FDIVR */
    static const uint8_t iarith32[8] = { 22, 23, 16, 16, 22, 22, 85, 85 };
    static const uint8_t iarith16[8] = { 24, 25, 17, 17, 24, 24, 87, 87 };
    const int r = m->reg;
    const bool pm = PE(c) && !VM86(c);
    if (m->mod != 3) {
        switch (op) {
        case 0xD8: return r == 1 ? 11 : arith[r];                   /* m32real */
        case 0xDC: return r == 1 ? 14 : arith[r];                   /* m64real */
        case 0xDA: return iarith32[r];
        case 0xDE: return iarith16[r];
        case 0xD9: {
            static const uint8_t t[8] = { 3, 3, 7, 7, 44, 4, 67, 3 };  /* FLD FST FSTP FLDENV FLDCW FSTENV FSTCW */
            return r == 4 ? (pm ? 34 : 44) : r == 6 ? (pm ? 56 : 67) : t[r];
        }
        case 0xDB: {
            static const uint8_t t[8] = { 11, 3, 31, 31, 3, 6, 3, 6 };   /* FILD FIST FISTP FLD m80 FSTP m80 */
            return t[r];
        }
        case 0xDD: {
            static const uint8_t t[8] = { 3, 3, 8, 8, 131, 3, 154, 3 };  /* FLD FST FSTP FRSTOR FSAVE FSTSW */
            return r == 4 ? (pm ? 120 : 131) : r == 6 ? (pm ? 143 : 154) : t[r];
        }
        default: {
            static const uint8_t t[8] = { 14, 3, 31, 31, 75, 13, 175, 31 };  /* FILD FIST FISTP FBLD FILD m64 FBSTP FISTP m64 */
            return t[r];
        }
        }
    }
    switch (op) {
    case 0xD8: case 0xDC: case 0xDE:
        return op == 0xDE && r == 3 ? 5 : arith[r];                 /* (FCOMPP) */
    case 0xD9:
        switch (r) {
        case 0: case 1: return 4;                                   /* FLD ST(i), FXCH */
        case 4: {
            static const uint8_t t[8] = { 6, 3, 3, 3, 4, 8, 3, 3 };  /* FCHS FABS FTST FXAM */
            return t[m->rm];
        }
        case 5: return m->rm == 0 || m->rm == 6 ? 4 : 8;            /* FLD1, FLDZ; the constants */
        case 6: {
            static const uint16_t t[8] = { 242, 311, 244, 289, 19, 94, 3, 3 };  /* F2XM1 FYL2X FPTAN FPATAN FXTRACT FPREM1 FDECSTP FINCSTP */
            return t[m->rm];
        }
        case 7: {
            static const uint16_t t[8] = { 84, 313, 85, 292, 29, 31, 241, 241 };  /* FPREM FYL2XP1 FSQRT FSINCOS FRNDINT FSCALE FSIN FCOS */
            return t[m->rm];
        }
        default: return 3;
        }
    case 0xDA: return 5;                                            /* FUCOMPP */
    case 0xDB: return m->rm == 3 ? 17 : m->rm == 2 ? 7 : 3;          /* FNINIT, FNCLEX */
    case 0xDD: return r == 4 || r == 5 ? 4 : 3;                     /* FUCOM(P); FFREE, FST(P) ST(i) */
    default: return 3;                                              /* FSTSW AX */
    }
}

static NOINLINE void esc_fpu(x86_t *c, uint8_t op, const modrm_t *m, bool o32)
{
    if (c->cr0 & (X86_CR0_EM | X86_CR0_TS)) {
        fault(c, 7);                /* the coprocessor isn't there, or its state is another task's */
    }
    if (!c->has_fpu) {
        return;
    }
    const bool ne = c->i486 && (c->cr0 & X86_CR0_NE);
    if (ne && c->fpu.error && fpu_waits(op, m)) {
        fault(c, 16);               /* (#MF: the 486's own report, at the next waiting instruction) */
    }
    uint8_t buf[108];
    int rd = 0, wr = 0;
    if (m->mod != 3) {
        x87_operand(&c->fpu, op, m->reg, o32, &rd, &wr);
        for (int i = 0; i < rd || i < wr; i++) {
            buf[i] = rd8(c, m->seg, m->off + i);
        }
    }
    bool error = c->fpu.error;
    const int t = x87_exec(c, op, m->mod, m->reg, m->rm, buf, m->off, c->seg[m->seg].sel, o32);
    c->clk += c->i486 ? fpu486_clocks(c, op, m) : t;
    for (int i = 0; i < wr; i++) {
        wr8(c, m->seg, m->off + i, buf[i]);
    }
    /* (the ERROR line: with NE the 486 reports by #MF instead) */
    if (c->fpu.error != error && c->bus.fpu_error && (!c->fpu.error || !ne)) {
        c->bus.fpu_error(c->bus.ctx, c->fpu.error);
    }
}

/* INVLPG: the TLB's entry for the page, if it has it */
static void invlpg(x86_t *c, uint32_t lin)
{
    tlb_t *t = &((tlb_t *)c->tlb)[(lin >> 12) & (TLB_N - 1)];
    if (t->tag == ((lin & ~0xFFFu) | 1)) {
        t->tag = 0;
    }
    c->win_n = 0;
    c->resync = true;
}

/* CPUID (the 486DX2): leaf 0 the highest leaf and "GenuineIntel", leaf 1
 * (and beyond: the highest's) family 4, model 3 (the DX2), stepping 5, the
 * FPU its only feature
 */
static void cpuid(x86_t *c)
{
    if (EAX == 0) {
        EAX = 1;
        EBX = 0x756E6547;           /* "Genu" */
        EDX = 0x49656E69;           /* "ineI" */
        ECX = 0x6C65746E;           /* "ntel" */
        return;
    }
    EAX = 0x435;
    EBX = ECX = 0;
    EDX = c->has_fpu ? 1 : 0;
}

static NOINLINE void op_0f(x86_t *c, code_t *q, int so, bool o32, bool a32, bool lock);

/* LOCK is allowed on these with a memory destination only (else #UD) */
static INLINE void lock_check(x86_t *c, bool lock, const modrm_t *m)
{
    if (UNLIKELY(lock && m->mod == 3)) {
        undefined(c);
    }
}

static INLINE void execute_op(x86_t *c, code_t *q)
{
    modrm_t m;
    uint32_t v;
    int so = -1, rep = 0;
    bool o32 = c->seg[CS].big, a32 = o32, lock = false, capped = false;
#define ds  (so >= 0 ? so : DS)
#define OW  (o32 ? 2 : 1)

    uint8_t op = fetch8(c, q);
dispatch:
    switch (op) {
    case 0x26: case 0x2E: case 0x36: case 0x3E:
        so = (op >> 3) & 3;
        goto prefix;
    case 0x64: case 0x65:
        so = op - 0x60;             /* FS, GS */
        goto prefix;
    case 0x66:
        o32 = !c->seg[CS].big;
        goto prefix;
    case 0x67:
        a32 = !c->seg[CS].big;
        goto prefix;
    case 0xF0:
        lock = true;
        goto prefix;
    case 0xF2: case 0xF3:
        rep = op;
    prefix:
        c->clk += c->i486;          /* (the 486 decodes a prefix a clock) */
        if (!capped) {
            /* Prefixes make an instruction longer than 15 bytes: the fast
             * reads cut at its 15th (back after it: resync)
             */
            uintptr_t cap = q->base + c->eip0 + 15;
            if (q->end > cap) {
                q->end = cap;
            }
            c->resync = true;
            capped = true;
        }
        op = fetch8(c, q);
        goto dispatch;

    /* ADD OR ADC SBB AND SUB XOR CMP */
#define ALU(f) \
    case 0x00 + f: case 0x08 + f: case 0x10 + f: case 0x18 + f: \
    case 0x20 + f: case 0x28 + f: case 0x30 + f: case 0x38 + f:
    ALU(0) ALU(1) ALU(2) ALU(3) {
        const int w = (op & 1) ? OW : 0, aop = op >> 3;
        decode(c, q, &m, so, a32);
        if (op & 2) {
            if (lock) {
                undefined(c);
            }
            v = alu(c, aop, reg_get(c, m.reg, w), get_rm(c, &m, w), w);
            if (aop != 7) {
                reg_set(c, m.reg, v, w);
            }
        } else {
            if (aop == 7 && lock) {
                undefined(c);
            }
            lock_check(c, lock, &m);
            v = alu(c, aop, get_rm(c, &m, w), reg_get(c, m.reg, w), w);
            if (aop != 7) {
                set_rm(c, &m, v, w);
            }
        }
        c->clk += CK(m.mod == 3 ? 2 : (op & 2) ? 6 : aop == 7 ? 5 : 7,    /* (r, r/m 6; CMP r/m, r 5) */
                     m.mod == 3 ? 1 : (op & 2) || aop == 7 ? 2 : 3);
        break;
    }
    ALU(4) ALU(5) {
        const int w = (op & 1) ? OW : 0, aop = op >> 3;
        if (lock) {
            undefined(c);
        }
        v = alu(c, aop, reg_get(c, 0, w), w == 0 ? fetch8(c, q) : fetchw(c, q, o32), w);
        if (aop != 7) {
            reg_set(c, 0, v, w);
        }
        c->clk += CK(2, 1);
        break;
    }
#undef ALU

    case 0x06: case 0x0E: case 0x16: case 0x1E:     /* PUSH seg */
        if (lock) {
            undefined(c);
        }
        push_sreg(c, c->seg[(op >> 3) & 3].sel, o32);
        c->clk += CK(2, 3);
        break;
    case 0x07: case 0x17: case 0x1F: {              /* POP seg */
        if (lock) {
            undefined(c);
        }
        const int s = (op >> 3) & 3;
        uint32_t sp = sp_get(c);
        uint16_t sel = rd16(c, SS, sp);
        load_seg(c, s, sel);
        sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
        if (s == SS) {
            c->inhibit = true;
        }
        c->clk += CK(PE(c) && !VM86(c) ? 21 : 7, 3);      /* (the 486's protected mode: pm_load_seg()) */
        break;
    }
    case 0x0F:
        op_0f(c, q, so, o32, a32, lock);
        break;
    case 0x27: if (lock) undefined(c); daa(c); c->clk += CK(4, 2); break;
    case 0x2F: if (lock) undefined(c); das(c); c->clk += CK(4, 2); break;
    case 0x37: if (lock) undefined(c); aaa(c); c->clk += CK(4, 3); break;
    case 0x3F: if (lock) undefined(c); aas(c); c->clk += CK(4, 3); break;

    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
        if (lock) {
            undefined(c);
        }
        reg_set(c, op & 7, inc(c, reg_get(c, op & 7, OW), OW), OW);
        c->clk += CK(2, 1);
        break;
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        if (lock) {
            undefined(c);
        }
        reg_set(c, op & 7, dec(c, reg_get(c, op & 7, OW), OW), OW);
        c->clk += CK(2, 1);
        break;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        if (lock) {
            undefined(c);
        }
        push(c, reg_get(c, op & 7, OW), o32);       /* (PUSH SP: the value before) */
        c->clk += CK(2, 1);
        break;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        if (lock) {
            undefined(c);
        }
        v = pop(c, o32);
        reg_set(c, op & 7, v, OW);
        c->clk += CK(4, 1);
        break;
    case 0x60: {                                    /* PUSHA, PUSHAD */
        if (lock) {
            undefined(c);
        }
        /* From the lowest address up (EDI first): a fault leaves what was
         * written so far (the 386)
         */
        uint32_t sp = sp_get(c), n = o32 ? 4 : 2;
        for (int r = 7; r >= 0; r--) {
            uint32_t val = r == 4 ? sp : reg_get(c, r, OW);
            uint32_t at = (sp - (r + 1) * n) & sp_mask(c);
            wrw(c, SS, at, val, OW);
        }
        sp_set(c, (sp - 8 * n) & sp_mask(c));
        c->clk += CK(18, 11);
        break;
    }
    case 0x61: {                                    /* POPA, POPAD */
        if (lock) {
            undefined(c);
        }
        /* From the lowest address up, each register as it's read (a fault
         * leaves those loaded: the 386); POPAD on a 16-bit stack takes
         * ESP's top half from the ESP it skips
         */
        uint32_t sp = sp_get(c), n = o32 ? 4 : 2, esp_image = 0;
        for (int r = 7; r >= 0; r--) {
            uint32_t val = rdw(c, SS, (sp + (7 - r) * n) & sp_mask(c), OW);
            if (r != 4) {
                reg_set(c, r, val, OW);
            } else {
                esp_image = val;
            }
        }
        sp_set(c, (sp + 8 * n) & sp_mask(c));
        if (o32 && !stack32(c)) {
            ESP = (ESP & 0xFFFF) | (esp_image & 0xFFFF0000);
        }
        c->clk += CK(24, 9);
        break;
    }
    case 0x62: {                                    /* BOUND */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        int32_t idx, lo, hi;
        if (o32) {
            idx = (int32_t)R32(m.reg);
            lo = (int32_t)rd32(c, m.seg, m.off);
            hi = (int32_t)rd32(c, m.seg, a32 ? m.off + 4 : (m.off + 4) & 0xFFFF);
        } else {
            idx = (int16_t)R16(m.reg);
            lo = (int16_t)rd16(c, m.seg, m.off);
            hi = (int16_t)rd16(c, m.seg, a32 ? m.off + 2 : (m.off + 2) & 0xFFFF);
        }
        if (idx < lo || idx > hi) {
            fault(c, 5);
        }
        c->clk += CK(10, 7);
        break;
    }
    case 0x63: {                                    /* ARPL: protected mode */
        if (!PE(c) || VM86(c) || lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        uint16_t d = (uint16_t)get_rm(c, &m, 1), sr = R16(m.reg);
        materialize(c);
        if ((d & 3) < (sr & 3)) {
            set_rm(c, &m, (uint16_t)((d & ~3) | (sr & 3)), 1);
            c->eflags |= ZF;
        } else {
            c->eflags &= ~(uint32_t)ZF;
        }
        c->clk += CK(20, 9);
        break;
    }
    case 0x68:
        if (lock) {
            undefined(c);
        }
        push(c, fetchw(c, q, o32), o32);
        c->clk += CK(2, 1);
        break;
    case 0x6A:
        if (lock) {
            undefined(c);
        }
        push(c, (uint32_t)(int32_t)(int8_t)fetch8(c, q), o32);
        c->clk += CK(2, 1);
        break;
    case 0x69: case 0x6B: {                         /* IMUL r, r/m, imm */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        uint32_t a = get_rm(c, &m, OW);
        uint32_t b = op == 0x6B ? (uint32_t)(int32_t)(int8_t)fetch8(c, q) : fetchw(c, q, o32);
        reg_set(c, m.reg, imul2(c, a, b, OW), OW);
        v = mul_clocks(b, true, OW);                /* (the immediate the multiplier) */
        c->clk += CK(v + (m.mod != 3 ? 3 : 0), v + 4);
        break;
    }
    case 0x6C: case 0x6D: case 0x6E: case 0x6F:     /* INS, OUTS */
        if (lock) {
            undefined(c);
        }
        IO_CHECK(c, DX, (op & 1) ? (o32 ? 4 : 2) : 1);
        sync(c, q);
        string_op(c, op, rep, so, (op & 1) ? OW : 0, a32);
        break;

    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        if (cond(c, op & 15)) {
            uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += CK(7, 3);
        } else {
            c->clk += CK(3, 1);
        }
        break;
    }

    case 0x80: case 0x81: case 0x82: case 0x83: {   /* group 1: ALU r/m, imm */
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        if (m.reg == 7) {
            if (lock) {
                undefined(c);
            }
        } else {
            lock_check(c, lock, &m);
        }
        uint32_t a = get_rm(c, &m, w);
        uint32_t b = op == 0x81 ? fetchw(c, q, o32) :
                     op == 0x83 ? (uint32_t)(int32_t)(int8_t)fetch8(c, q) & wmask[w] : fetch8(c, q);
        v = alu(c, m.reg, a, b, w);
        if (m.reg != 7) {
            set_rm(c, &m, v, w);
        }
        c->clk += CK(m.mod == 3 ? 2 : m.reg == 7 ? 5 : 7, m.mod == 3 ? 1 : m.reg == 7 ? 2 : 3);
        break;
    }
    case 0x84: case 0x85: {                         /* TEST */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        alu(c, 4, get_rm(c, &m, w), reg_get(c, m.reg, w), w);
        c->clk += CK(m.mod == 3 ? 2 : 5, m.mod == 3 ? 1 : 2);
        break;
    }
    case 0x86: case 0x87: {                         /* XCHG */
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        lock_check(c, lock, &m);
        v = get_rm(c, &m, w);
        set_rm(c, &m, reg_get(c, m.reg, w), w);
        reg_set(c, m.reg, v, w);
        c->clk += m.mod == 3 ? 3 : 5;      /* (the 486's the same) */
        break;
    }
    case 0x88: case 0x89: {                         /* MOV r/m, r */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        set_rm(c, &m, reg_get(c, m.reg, w), w);
        c->clk += CK(2, 1);
        break;
    }
    case 0x8A: case 0x8B: {                         /* MOV r, r/m */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        reg_set(c, m.reg, get_rm(c, &m, w), w);
        c->clk += CK(m.mod == 3 ? 2 : 4, 1);
        break;
    }
    case 0x8C:                                      /* MOV r/m, sreg */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.reg > 5) {
            undefined(c);
        }
        if (m.mod == 3) {
            reg_set(c, m.rm, c->seg[m.reg].sel, OW);  /* (32 bits: zero-extended) */
        } else {
            wr16(c, m.seg, m.off, c->seg[m.reg].sel);
        }
        c->clk += CK(2, 3);
        break;
    case 0x8D:                                      /* LEA */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, -1, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        reg_set(c, m.reg, m.off, OW);
        c->clk += CK(2, 1);
        break;
    case 0x8E:                                      /* MOV sreg, r/m */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.reg == CS || m.reg > 5) {
            undefined(c);
        }
        load_seg(c, m.reg, (uint16_t)get_rm(c, &m, 1));
        if (m.reg == SS) {
            c->inhibit = true;
        }
        c->clk += CK((PE(c) && !VM86(c) ? 18 : 2) + (m.mod != 3), 3);     /* (protected mode: the descriptor) */
        break;
    case 0x8F:                                      /* POP r/m */
        if (lock) {
            undefined(c);
        }
        {
            /* The pop first: the address with ESP after it (as the 386 does) */
            uint32_t sp = sp_get(c);
            v = rdw(c, SS, sp, OW);
            sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
            decode(c, q, &m, so, a32);
            if (m.reg != 0) {
                sp_set(c, sp);
                undefined(c);
            }
            set_rm(c, &m, v, OW);
        }
        c->clk += CK(5, m.mod == 3 ? 4 : 6);
        break;
    case 0x90:
        if (lock) {
            undefined(c);
        }
        c->clk += CK(3, 1);
        break;
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
        if (lock) {
            undefined(c);
        }
        v = reg_get(c, op & 7, OW);
        reg_set(c, op & 7, reg_get(c, 0, OW), OW);
        reg_set(c, 0, v, OW);
        c->clk += 3;
        break;
    case 0x98:                                      /* CBW, CWDE */
        if (lock) {
            undefined(c);
        }
        if (o32) {
            EAX = (uint32_t)(int32_t)(int16_t)AX;
        } else {
            AX = (uint16_t)(int16_t)(int8_t)AL;
        }
        c->clk += 3;
        break;
    case 0x99:                                      /* CWD, CDQ */
        if (lock) {
            undefined(c);
        }
        if (o32) {
            EDX = (EAX & 0x80000000) ? 0xFFFFFFFF : 0;
        } else {
            DX = (AX & 0x8000) ? 0xFFFF : 0;
        }
        c->clk += CK(2, 3);
        break;
    case 0x9A: {                                    /* CALL far */
        if (lock) {
            undefined(c);
        }
        uint32_t ip = fetchw(c, q, o32);
        uint16_t cs = fetch16(c, q);
        far_call(c, q, cs, ip, o32);
        c->clk += CK(17, 18);
        break;
    }
    case 0x9B:                                      /* WAIT */
        if (lock) {
            undefined(c);
        }
        if ((c->cr0 & (X86_CR0_MP | X86_CR0_TS)) == (X86_CR0_MP | X86_CR0_TS)) {
            fault(c, 7);
        }
        if (c->i486 && (c->cr0 & X86_CR0_NE) && c->has_fpu && c->fpu.error) {
            fault(c, 16);
        }
        c->clk += CK(6, 1);
        break;
    case 0x9C:                                      /* PUSHF, PUSHFD */
        if (lock) {
            undefined(c);
        }
        v86_iopl(c);
        push(c, get_eflags(c), o32);
        c->clk += CK(4, PE(c) && !VM86(c) ? 3 : 4);
        break;
    case 0x9D:                                      /* POPF, POPFD */
        if (lock) {
            undefined(c);
        }
        v86_iopl(c);
        v = pop(c, o32);
        if (PE(c)) {
            set_pm_flags(c, v, o32 ? 0x7FD5 | c->eflags_ext : 0x7FD5, c->cpl);
        } else {
            set_eflags(c, v, o32 ? 0x7FD5 | c->eflags_ext : 0x7FD5);
        }
        c->clk += CK(5, PE(c) && !VM86(c) ? 6 : 9);
        break;
    case 0x9E:                                      /* SAHF */
        if (lock) {
            undefined(c);
        }
        materialize(c);
        c->eflags = (c->eflags & ~(uint32_t)(CF | PF | AF | ZF | SF)) | (AH & (CF | PF | AF | ZF | SF));
        c->clk += CK(3, 2);
        break;
    case 0x9F:                                      /* LAHF */
        if (lock) {
            undefined(c);
        }
        AH = (uint8_t)get_eflags(c);
        c->clk += CK(2, 3);
        break;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {   /* MOV AL/AX, moffs */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        uint32_t off = a32 ? fetch32(c, q) : fetch16(c, q);
        if (op & 2) {
            wrw(c, ds, off, reg_get(c, 0, w), w);
        } else {
            reg_set(c, 0, rdw(c, ds, off, w), w);
        }
        c->clk += CK((op & 2) ? 2 : 4, 1);
        break;
    }
    case 0xA4: case 0xA5: case 0xA6: case 0xA7:
    case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        string_op(c, op, rep, so, (op & 1) ? OW : 0, a32);
        break;
    case 0xA8: case 0xA9: {                         /* TEST AL/AX, imm */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        alu(c, 4, reg_get(c, 0, w), w == 0 ? fetch8(c, q) : fetchw(c, q, o32), w);
        c->clk += CK(2, 1);
        break;
    }
    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        if (lock) {
            undefined(c);
        }
        R8(op & 7) = fetch8(c, q);
        c->clk += CK(2, 1);
        break;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        if (lock) {
            undefined(c);
        }
        reg_set(c, op & 7, fetchw(c, q, o32), OW);
        c->clk += CK(2, 1);
        break;
    case 0xC0: case 0xC1: case 0xD0: case 0xD1: case 0xD2: case 0xD3: {   /* shifts */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        unsigned n = op < 0xD0 ? fetch8(c, q) : op < 0xD2 ? 1 : R8(1);
        v = get_rm(c, &m, w);
        set_rm(c, &m, shift(c, m.reg, v, n, w), w);
        c->clk += CK(m.reg == 2 || m.reg == 3 ? (m.mod == 3 ? 9 : 10) : (m.mod == 3 ? 3 : 7),  /* (RCL, RCR) */
                     m.reg == 2 || m.reg == 3 ? (op == 0xD0 || op == 0xD1 ? (m.mod == 3 ? 3 : 4) : (m.mod == 3 ? 9 : 10)) :
                     m.mod == 3 ? (op < 0xD0 ? 2 : 3) : 4);
        break;
    }
    case 0xC2: case 0xC3: {                         /* RET near */
        if (lock) {
            undefined(c);
        }
        uint16_t n = op == 0xC2 ? fetch16(c, q) : 0;
        uint32_t sp = sp_get(c);
        uint32_t ip = rdw(c, SS, sp, OW);
        if (!o32) {
            ip &= 0xFFFF;
        }
        jump(c, q, ip);
        sp_set(c, (sp + (o32 ? 4 : 2) + n) & sp_mask(c));
        c->clk += CK(10, 5);
        break;
    }
    case 0xC4: case 0xC5: {                         /* LES, LDS */
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        v = rdw(c, m.seg, m.off, OW);
        uint16_t sel = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
        load_seg(c, op == 0xC4 ? ES : DS, sel);
        reg_set(c, m.reg, v, OW);
        c->clk += CK(PE(c) && !VM86(c) ? 22 : 7, 6);
        break;
    }
    case 0xC6: case 0xC7: {                         /* MOV r/m, imm */
        if (lock) {
            undefined(c);
        }
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        v = w == 0 ? fetch8(c, q) : fetchw(c, q, o32);
        if (m.reg != 0) {
            undefined(c);
        }
        set_rm(c, &m, v, w);
        c->clk += CK(2, 1);
        break;
    }
    case 0xC8: {                                    /* ENTER */
        if (lock) {
            undefined(c);
        }
        uint16_t size = fetch16(c, q);
        uint8_t level = fetch8(c, q) & 31;
        const uint32_t n = o32 ? 4 : 2, mask = sp_mask(c);
        uint32_t sp = (sp_get(c) - n) & mask;
        wrw(c, SS, sp, reg_get(c, 5, OW), OW);
        uint32_t frame = sp;
        uint32_t bp = stack32(c) ? EBP : R16(5);
        for (int i = 1; i < level; i++) {
            bp = (bp - n) & mask;
            sp = (sp - n) & mask;
            wrw(c, SS, sp, rdw(c, SS, bp, OW), OW);
        }
        if (level) {
            sp = (sp - n) & mask;
            wrw(c, SS, sp, frame, OW);
        }
        sp = (sp - size) & mask;
        /* (the last write's faults first: nothing changed before them) */
        reg_set(c, 5, frame, OW);
        sp_set(c, sp);
        c->clk += CK(level == 0 ? 10 : level == 1 ? 12 : 15 + 4 * (level - 1),
                     level == 0 ? 14 : level == 1 ? 17 : 17 + 3 * level);
        break;
    }
    case 0xC9: {                                    /* LEAVE */
        if (lock) {
            undefined(c);
        }
        uint32_t sp = stack32(c) ? EBP : R16(5);
        v = rdw(c, SS, sp, OW);
        sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
        reg_set(c, 5, v, OW);
        c->clk += CK(4, 5);
        break;
    }
    case 0xCA: case 0xCB: {                         /* RET far */
        if (lock) {
            undefined(c);
        }
        uint16_t n = op == 0xCA ? fetch16(c, q) : 0;
        if (PE(c) && !VM86(c)) {
            sync(c, q);
            pm_return(c, n, false, o32);
            c->clk += CK(18, 13);
            break;
        }
        uint32_t sp = sp_get(c), sz = o32 ? 4 : 2;
        uint32_t ip = rdw(c, SS, sp, OW);
        uint16_t cs = (uint16_t)rdw(c, SS, (sp + sz) & sp_mask(c), OW);     /* (a doubleword's slot) */
        far_jump(c, q, cs, o32 ? ip : ip & 0xFFFF, o32);
        sp_set(c, (sp + 2 * sz + n) & sp_mask(c));
        c->clk += CK(18, n ? 14 : 13);
        break;
    }
    case 0xCC:
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        v = int_clk(c, CK(33, 26));
        soft_interrupt(c, 3);
        c->clk += v;
        break;
    case 0xCD: {
        if (lock) {
            undefined(c);
        }
        uint8_t n = fetch8(c, q);
        v86_iopl(c);
        sync(c, q);
        v = int_clk(c, CK(37, 30));
        soft_interrupt(c, n);
        c->clk += v;
        break;
    }
    case 0xCE:
        if (lock) {
            undefined(c);
        }
        if (get_of(c)) {
            sync(c, q);
            v = int_clk(c, CK(35, 28));
            soft_interrupt(c, 4);
            c->clk += v;
        } else {
            c->clk += 3;
        }
        break;
    case 0xCF: {                                    /* IRET, IRETD */
        if (lock) {
            undefined(c);
        }
        v86_iopl(c);
        if (PE(c) && !VM86(c)) {
            sync(c, q);
            pm_return(c, 0, true, o32);
            c->clk += CK(22, 15);
            break;
        }
        uint32_t sp = sp_get(c), sz = o32 ? 4 : 2;
        uint32_t ip = rdw(c, SS, sp, OW);
        uint16_t cs = (uint16_t)rdw(c, SS, (sp + sz) & sp_mask(c), OW);
        uint32_t f = rdw(c, SS, (sp + 2 * sz) & sp_mask(c), OW);
        if (!o32) {
            ip &= 0xFFFF;
        }
        far_jump(c, q, cs, ip, o32);
        sp_set(c, (sp + 3 * sz) & sp_mask(c));
        if (VM86(c)) {
            set_pm_flags(c, f, o32 ? 0x7FD5 | X86_RF | c->eflags_ext : 0x7FD5, 3);
        } else {
            set_eflags(c, f, o32 ? 0x7FD5 | X86_RF | c->eflags_ext : 0x7FD5);
        }
        c->clk += CK(22, 15);
        break;
    }
    case 0xD4: {                                    /* AAM */
        if (lock) {
            undefined(c);
        }
        uint8_t n = fetch8(c, q);
        if (n == 0) {
            /* Before the fault: SF, ZF and PF from AL >> 1, the others
             * clear (the 386EX, all 12 of the suite's cases)
             */
            set_szp(c, (uint32_t)AL >> 1, 0, 0, CF | AF | OF);
            div_error(c);
        }
        uint8_t al = AL;
        AH = (uint8_t)(al / n);
        AL = (uint8_t)(al % n);
        set_szp(c, AL, 0, 0, CF | AF | OF);
        c->clk += CK(17, 15);
        break;
    }
    case 0xD5: {                                    /* AAD */
        if (lock) {
            undefined(c);
        }
        uint8_t n = fetch8(c, q);
        uint8_t r = (uint8_t)(AL + AH * n);
        alu(c, 0, AL, (uint8_t)(AH * n), 0);        /* (the flags of the addition) */
        AL = r;
        AH = 0;
        c->clk += CK(19, 14);
        break;
    }
    case 0xD6:                                      /* SALC */
        if (lock) {
            undefined(c);
        }
        AL = get_cf(c) ? 0xFF : 0;
        c->clk += 2;
        break;
    case 0xD7:                                      /* XLAT */
        if (lock) {
            undefined(c);
        }
        AL = rd8(c, ds, a32 ? EBX + AL : (uint16_t)(R16(3) + AL));
        c->clk += CK(5, 4);
        break;
    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        if (lock) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        sync(c, q);
        esc_fpu(c, op, &m, o32);
        break;
    case 0xE0: case 0xE1: case 0xE2: {              /* LOOPNZ LOOPZ LOOP */
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        uint32_t n;
        if (a32) {
            n = --ECX;
        } else {
            n = --CX;
        }
        bool z = op == 0xE2 ? true : (get_zf(c) == (op == 0xE1));
        if (n != 0 && z) {
            uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += CK(11, op == 0xE2 ? 7 : 9);
        } else {
            c->clk += CK(4, 6);
        }
        break;
    }
    case 0xE3: {                                    /* JCXZ, JECXZ */
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        if ((a32 ? ECX : CX) == 0) {
            uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += CK(9, 8);
        } else {
            c->clk += 5;
        }
        break;
    }
    case 0xE4: case 0xE5: {                         /* IN imm */
        if (lock) {
            undefined(c);
        }
        uint8_t port = fetch8(c, q);
        IO_CHECK(c, port, (op & 1) ? (o32 ? 4 : 2) : 1);
        sync(c, q);
        reg_set(c, 0, in_w(c, port, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += c->i486 ? io_clk(c, 14, 9, 29) : io_clk(c, 12, 6, 26);
        break;
    }
    case 0xE6: case 0xE7: {                         /* OUT imm */
        if (lock) {
            undefined(c);
        }
        uint8_t port = fetch8(c, q);
        IO_CHECK(c, port, (op & 1) ? (o32 ? 4 : 2) : 1);
        sync(c, q);
        out_w(c, port, reg_get(c, 0, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += c->i486 ? io_clk(c, 16, 11, 31) : io_clk(c, 10, 4, 24);
        break;
    }
    case 0xE8: {                                    /* CALL near */
        if (lock) {
            undefined(c);
        }
        uint32_t d = fetchw(c, q, o32);
        uint32_t ret = EIP(q);
        uint32_t ip = ret + d;
        if (!o32) {
            ip &= 0xFFFF;
        }
        const x86_seg_t *g = &c->seg[CS];
        if (ip > g->rhi || ip < g->rlo) {
            fault(c, 13);
        }
        push(c, ret, o32);
        jump(c, q, ip);
        c->clk += CK(7, 3);
        break;
    }
    case 0xE9: {                                    /* JMP near */
        if (lock) {
            undefined(c);
        }
        uint32_t d = fetchw(c, q, o32);
        uint32_t ip = EIP(q) + d;
        jump(c, q, o32 ? ip : ip & 0xFFFF);
        c->clk += CK(7, 3);
        break;
    }
    case 0xEA: {                                    /* JMP far */
        if (lock) {
            undefined(c);
        }
        uint32_t ip = fetchw(c, q, o32);
        uint16_t cs = fetch16(c, q);
        far_jump(c, q, cs, ip, o32);
        c->clk += CK(12, 17);
        break;
    }
    case 0xEB: {
        if (lock) {
            undefined(c);
        }
        int8_t d = (int8_t)fetch8(c, q);
        uint32_t ip = EIP(q) + (uint32_t)(int32_t)d;
        jump(c, q, o32 ? ip : ip & 0xFFFF);
        c->clk += CK(7, 3);
        break;
    }
    case 0xEC: case 0xED:                           /* IN DX */
        if (lock) {
            undefined(c);
        }
        IO_CHECK(c, DX, (op & 1) ? (o32 ? 4 : 2) : 1);
        sync(c, q);
        reg_set(c, 0, in_w(c, DX, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += c->i486 ? io_clk(c, 14, 8, 28) : io_clk(c, 13, 7, 27);
        break;
    case 0xEE: case 0xEF:                           /* OUT DX */
        if (lock) {
            undefined(c);
        }
        IO_CHECK(c, DX, (op & 1) ? (o32 ? 4 : 2) : 1);
        sync(c, q);
        out_w(c, DX, reg_get(c, 0, (op & 1) ? OW : 0), (op & 1) ? OW : 0);
        c->clk += c->i486 ? io_clk(c, 16, 10, 30) : io_clk(c, 11, 5, 25);
        break;
    case 0xF1:                                      /* ICEBP: interrupt 1 */
        if (lock) {
            undefined(c);
        }
        sync(c, q);
        interrupt(c, 1);
        break;
    case 0xF4:                                      /* HLT */
        if (lock) {
            undefined(c);
        }
        cpl0(c);
        c->halted = true;
        c->clk += CK(5, 4);
        break;
    case 0xF5:
        if (lock) {
            undefined(c);
        }
        set_flag(c, CF, !get_cf(c));
        c->clk += 2;
        break;
    case 0xF6: case 0xF7: {                         /* group 3 */
        const int w = (op & 1) ? OW : 0;
        decode(c, q, &m, so, a32);
        switch (m.reg) {
        case 0: case 1:                             /* TEST r/m, imm */
            if (lock) {
                undefined(c);
            }
            v = get_rm(c, &m, w);
            alu(c, 4, v, w == 0 ? fetch8(c, q) : fetchw(c, q, o32), w);
            c->clk += CK(m.mod == 3 ? 2 : 5, m.mod == 3 ? 1 : 2);
            break;
        case 2:                                     /* NOT */
            lock_check(c, lock, &m);
            set_rm(c, &m, ~get_rm(c, &m, w) & wmask[w], w);
            c->clk += CK(m.mod == 3 ? 2 : 6, m.mod == 3 ? 1 : 3);
            break;
        case 3:                                     /* NEG */
            lock_check(c, lock, &m);
            v = get_rm(c, &m, w);
            set_rm(c, &m, alu(c, 5, 0, v, w), w);
            c->clk += CK(m.mod == 3 ? 2 : 6, m.mod == 3 ? 1 : 3);
            break;
        default:                                    /* MUL IMUL DIV IDIV */
            if (lock) {
                undefined(c);
            }
            v = get_rm(c, &m, w);
            muldiv(c, m.reg, v, w);
            c->clk += c->i486 ? muldiv486_clocks(m.reg, v, w) : muldiv_clocks(m.reg, v, w) + (m.mod != 3 ? 3 : 0);
            break;
        }
        break;
    }
    case 0xF8: if (lock) undefined(c); set_flag(c, CF, false); c->clk += 2; break;
    case 0xF9: if (lock) undefined(c); set_flag(c, CF, true); c->clk += 2; break;
    case 0xFA:
        if (lock) {
            undefined(c);
        }
        iopl_check(c);
        c->eflags &= ~(uint32_t)IF;
        c->clk += CK(3, 5);
        break;
    case 0xFB:
        if (lock) {
            undefined(c);
        }
        iopl_check(c);
        if (!(c->eflags & IF)) {
            c->inhibit = true;
        }
        c->eflags |= IF;
        c->clk += CK(3, 5);
        break;
    case 0xFC: if (lock) undefined(c); c->eflags &= ~(uint32_t)DF; c->clk += 2; break;
    case 0xFD: if (lock) undefined(c); c->eflags |= DF; c->clk += 2; break;
    case 0xFE:                                      /* group 4: INC, DEC r/m8; the BIOS trap */
        decode(c, q, &m, so, a32);
        if (m.reg == 7 && m.mod == 0 && m.rm == 0 && !a32) {
            uint8_t n = fetch8(c, q);
            uint32_t lin = (c->seg[CS].base + c->eip0) & c->addr_mask;
            if (lin >= c->trap_lo && lin < c->trap_hi && c->bus.trap) {
                sync(c, q);
                c->ip_set = true;           /* (EIP as the trap leaves it) */
                c->bus.trap(c->bus.ctx, c, n);
                c->clk += 20;
                break;
            }
            undefined(c);
        }
        if (m.reg > 1) {
            undefined(c);
        }
        lock_check(c, lock, &m);
        v = get_rm(c, &m, 0);
        set_rm(c, &m, m.reg == 0 ? inc(c, v, 0) : dec(c, v, 0), 0);
        c->clk += CK(m.mod == 3 ? 2 : 6, m.mod == 3 ? 1 : 3);
        break;
    case 0xFF:                                      /* group 5 */
        decode(c, q, &m, so, a32);
        switch (m.reg) {
        case 0: case 1:
            lock_check(c, lock, &m);
            v = get_rm(c, &m, OW);
            set_rm(c, &m, m.reg == 0 ? inc(c, v, OW) : dec(c, v, OW), OW);
            c->clk += CK(m.mod == 3 ? 2 : 6, m.mod == 3 ? 1 : 3);
            break;
        case 2: {                                   /* CALL near r/m */
            if (lock) {
                undefined(c);
            }
            uint32_t ip = get_rm(c, &m, OW);
            uint32_t ret = EIP(q);
            const x86_seg_t *g = &c->seg[CS];
            if (ip > g->rhi || ip < g->rlo) {
                fault(c, 13);
            }
            push(c, ret, o32);
            jump(c, q, ip);
            c->clk += CK(m.mod == 3 ? 7 : 10, 5);
            break;
        }
        case 3: {                                   /* CALL far m */
            if (lock || m.mod == 3) {
                undefined(c);
            }
            uint32_t ip = rdw(c, m.seg, m.off, OW);
            uint16_t cs = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
            far_call(c, q, cs, o32 ? ip : ip & 0xFFFF, o32);
            c->clk += CK(22, 17);
            break;
        }
        case 4:                                     /* JMP near r/m */
            if (lock) {
                undefined(c);
            }
            jump(c, q, get_rm(c, &m, OW));
            c->clk += CK(m.mod == 3 ? 7 : 10, 5);
            break;
        case 5: {                                   /* JMP far m */
            if (lock || m.mod == 3) {
                undefined(c);
            }
            uint32_t ip = rdw(c, m.seg, m.off, OW);
            uint16_t cs = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
            far_jump(c, q, cs, o32 ? ip : ip & 0xFFFF, o32);
            c->clk += CK(17, 13);
            break;
        }
        case 6:                                     /* PUSH r/m */
            if (lock) {
                undefined(c);
            }
            push(c, get_rm(c, &m, OW), o32);
            c->clk += CK(5, 4);
            break;
        default:
            undefined(c);
        }
        break;
    default:
        undefined(c);
    }
#undef ds
#undef OW
}

/* The two-byte opcodes */
static NOINLINE void op_0f(x86_t *c, code_t *q, int so, bool o32, bool a32, bool lock)
{
    modrm_t m;
    uint32_t v;
    const int OW = o32 ? 2 : 1;
    uint8_t op = fetch8(c, q);
    /* LOCK: only BTS, BTR, BTC (and group 8's), the 486's CMPXCHG and XADD,
     * with memory
     */
    if (lock && !(op == 0xAB || op == 0xB3 || op == 0xBB || op == 0xBA ||
                  (c->i486 && (op == 0xB0 || op == 0xB1 || op == 0xC0 || op == 0xC1)))) {
        undefined(c);
    }
    switch (op) {
    case 0x00:                                      /* group 6: protected mode */
        if (!PE(c) || VM86(c)) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        switch (m.reg) {
        case 0:                                     /* SLDT */
            set_rm(c, &m, c->ldtr.sel, m.mod == 3 ? OW : 1);
            break;
        case 1:                                     /* STR */
            set_rm(c, &m, c->tr.sel, m.mod == 3 ? OW : 1);
            break;
        case 2:                                     /* LLDT */
            cpl0(c);
            load_ldt(c, (uint16_t)get_rm(c, &m, 1), 13);
            break;
        case 3:                                     /* LTR */
            cpl0(c);
            ltr(c, (uint16_t)get_rm(c, &m, 1));
            break;
        case 4: case 5: {                           /* VERR, VERW */
            desc_t d;
            bool ok = visible(c, (uint16_t)get_rm(c, &m, 1), &d, m.reg == 4 ? 2 : 3);
            set_flag(c, ZF, ok);
            break;
        }
        default:
            undefined(c);
        }
        c->clk += CK(20, m.reg < 2 ? 3 : m.reg == 3 ? 20 : 11);
        break;
    case 0x01:                                      /* group 7 */
        decode(c, q, &m, so, a32);
        switch (m.reg) {
        case 0: case 1: {                           /* SGDT, SIDT */
            if (m.mod == 3) {
                undefined(c);
            }
            uint32_t base = m.reg ? c->idtr.base : c->gdtr.base;
            uint16_t limit = m.reg ? c->idtr.limit : c->gdtr.limit;
            wr16(c, m.seg, m.off, limit);
            /* 16-bit operands: the base's top byte stored as 0 (the 386) */
            wr32(c, m.seg, a32 ? m.off + 2 : (m.off + 2) & 0xFFFF, o32 ? base : base & 0xFFFFFF);
            c->clk += CK(9, 10);
            break;
        }
        case 2: case 3: {                           /* LGDT, LIDT */
            if (m.mod == 3) {
                undefined(c);
            }
            cpl0(c);
            uint16_t limit = rd16(c, m.seg, m.off);
            uint32_t base = rd32(c, m.seg, a32 ? m.off + 2 : (m.off + 2) & 0xFFFF);
            if (!o32) {
                base &= 0xFFFFFF;
            }
            if (m.reg == 2) {
                c->gdtr.base = base;
                c->gdtr.limit = limit;
            } else {
                c->idtr.base = base;
                c->idtr.limit = limit;
            }
            c->clk += 11;
            break;
        }
        case 4:                                     /* SMSW */
            if (m.mod == 3) {
                reg_set(c, m.rm, o32 ? c->cr0 : (uint16_t)c->cr0, OW);
            } else {
                wr16(c, m.seg, m.off, (uint16_t)c->cr0);
            }
            c->clk += CK(2, m.mod == 3 ? 2 : 3);
            break;
        case 6: {                                   /* LMSW: PE can't be cleared by it */
            cpl0(c);
            uint16_t w = (uint16_t)get_rm(c, &m, 1);
            set_cr0(c, (c->cr0 & ~0xEu) | (w & 0xF) | (c->cr0 & X86_CR0_PE));
            c->clk += CK(10, 13);
            break;
        }
        case 7:                                     /* INVLPG (the 486) */
            if (!c->i486 || m.mod == 3) {
                undefined(c);
            }
            cpl0(c);
            invlpg(c, c->seg[m.seg].base + m.off);
            c->clk += 12;
            break;
        default:
            undefined(c);
        }
        break;
    case 0x02: case 0x03: {                         /* LAR, LSL: protected mode */
        if (!PE(c) || VM86(c)) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        desc_t d;
        bool ok = visible(c, (uint16_t)get_rm(c, &m, 1), &d, op == 0x02 ? 0 : 1);
        if (ok) {
            reg_set(c, m.reg, op == 0x02 ? (d.hi & 0x00FFFF00) : d_limit(&d), OW);
        }
        set_flag(c, ZF, ok);
        c->clk += CK(20, op == 0x02 ? 11 : 10);
        break;
    }
    case 0x08: case 0x09:                           /* INVD, WBINVD (the 486) */
        if (!c->i486) {
            undefined(c);
        }
        cpl0(c);
        cache_clear(c);             /* (written through: nothing to write back) */
        c->clk += op == 0x08 ? 4 : 5;
        break;
    case 0xA2:                                      /* CPUID (the DX2) */
        if (c->model != X86_80486DX2) {
            undefined(c);
        }
        cpuid(c);
        c->clk += 14;
        break;
    case 0xB0: case 0xB1: {                         /* CMPXCHG (the 486) */
        if (!c->i486) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        lock_check(c, lock, &m);
        const int w = (op & 1) ? OW : 0;
        const uint32_t d = get_rm(c, &m, w), a = reg_get(c, 0, w);
        alu(c, 7, a, d, w);         /* (CMP's flags: the accumulator less the destination) */
        if (((a ^ d) & wmask[w]) == 0) {
            set_rm(c, &m, reg_get(c, m.reg, w), w);
            c->clk += m.mod == 3 ? 6 : 7;
        } else {
            if (m.mod != 3) {
                set_rm(c, &m, d, w);    /* (the 486 writes the destination back unchanged) */
            }
            reg_set(c, 0, d, w);
            c->clk += m.mod == 3 ? 6 : 10;
        }
        break;
    }
    case 0xC0: case 0xC1: {                         /* XADD (the 486) */
        if (!c->i486) {
            undefined(c);
        }
        decode(c, q, &m, so, a32);
        lock_check(c, lock, &m);
        const int w = (op & 1) ? OW : 0;
        const uint32_t d = get_rm(c, &m, w);
        const uint32_t sum = alu(c, 0, d, reg_get(c, m.reg, w), w);
        reg_set(c, m.reg, d, w);
        set_rm(c, &m, sum, w);      /* (the destination last: XADD r, r leaves the sum) */
        c->clk += m.mod == 3 ? 3 : 4;
        break;
    }
    case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF:
        if (!c->i486) {                             /* BSWAP (the 486) */
            undefined(c);
        }
        if (o32) {
            R32(op & 7) = __builtin_bswap32(R32(op & 7));
        } else {
            R16(op & 7) = 0;        /* (undefined: the word cleared, as Bochs has it) */
        }
        c->clk += 1;
        break;
    case 0x06:                                      /* CLTS */
        cpl0(c);
        c->cr0 &= ~(uint32_t)X86_CR0_TS;
        c->clk += CK(5, 7);
        break;
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x26: {   /* MOV CRn/DRn/TRn */
        uint8_t b = fetch8(c, q);
        int reg = (b >> 3) & 7, rm = b & 7;      /* (the mod bits ignored: always registers) */
        cpl0(c);
        switch (op) {
        case 0x20:
            switch (reg) {
            case 0: R32(rm) = c->cr0; break;
            case 2: R32(rm) = c->cr2; break;
            case 3: R32(rm) = c->cr3; break;
            default: undefined(c);
            }
            break;
        case 0x22:
            switch (reg) {
            case 0: set_cr0(c, R32(rm)); break;
            case 2: c->cr2 = R32(rm); break;
            case 3: c->cr3 = R32(rm); tlb_flush(c); break;
            default: undefined(c);
            }
            break;
        case 0x21:
            if (reg == 4 || reg == 5) {
                reg += 2;           /* (DR4, DR5: DR6, DR7) */
            }
            R32(rm) = c->dr[reg];
            break;
        case 0x23:
            if (reg == 4 || reg == 5) {
                reg += 2;
            }
            c->dr[reg] = R32(rm);
            break;
        case 0x24:
            if (reg < (c->i486 ? 3 : 6)) {
                undefined(c);
            }
            R32(rm) = reg >= 6 ? c->tr67[reg - 6] : 0;  /* (the 486's cache test registers: 0) */
            break;
        default:
            if (reg < (c->i486 ? 3 : 6)) {
                undefined(c);
            }
            if (reg >= 6) {
                c->tr67[reg - 6] = R32(rm);
            }
            break;
        }
        c->clk += CK(6, op == 0x22 ? (reg == 0 ? 17 : 4) : op == 0x23 ? 10 : op == 0x21 ? 9 : 4);
        break;
    }
    case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
        uint32_t d = o32 ? fetch32(c, q) : (uint32_t)(int32_t)(int16_t)fetch16(c, q);
        if (cond(c, op & 15)) {
            uint32_t ip = EIP(q) + d;
            jump(c, q, o32 ? ip : ip & 0xFFFF);
            c->clk += CK(7, 3);
        } else {
            c->clk += CK(3, 1);
        }
        break;
    }
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F:
        decode(c, q, &m, so, a32);
        set_rm(c, &m, cond(c, op & 15) ? 1 : 0, 0);
        c->clk += CK(m.mod == 3 ? 4 : 5, m.mod == 3 ? 4 : 3);
        break;
    case 0xA0: case 0xA8:                           /* PUSH FS, GS */
        push_sreg(c, c->seg[op == 0xA0 ? FS : GS].sel, o32);
        c->clk += CK(2, 3);
        break;
    case 0xA1: case 0xA9: {                         /* POP FS, GS */
        uint32_t sp = sp_get(c);
        uint16_t sel = rd16(c, SS, sp);
        load_seg(c, op == 0xA1 ? FS : GS, sel);
        sp_set(c, (sp + (o32 ? 4 : 2)) & sp_mask(c));
        c->clk += CK(PE(c) && !VM86(c) ? 21 : 7, 3);
        break;
    }
    case 0xA3: case 0xAB: case 0xB3: case 0xBB:    /* BT BTS BTR BTC r/m, r */
        decode(c, q, &m, so, a32);
        if (op != 0xA3) {
            lock_check(c, lock, &m);
        }
        bit_op(c, &m, op == 0xA3 ? 4 : op == 0xAB ? 5 : op == 0xB3 ? 6 : 7, R32(m.reg), false, OW, a32);
        c->clk += CK(op == 0xA3 ? (m.mod == 3 ? 3 : 12) : (m.mod == 3 ? 6 : 13),
                     op == 0xA3 ? (m.mod == 3 ? 3 : 8) : (m.mod == 3 ? 6 : 13));
        break;
    case 0xBA:                                      /* group 8: BT* r/m, imm8 */
        decode(c, q, &m, so, a32);
        if (m.reg < 4) {
            undefined(c);
        }
        if (m.reg == 4 ? lock : (lock && m.mod == 3)) {
            undefined(c);
        }
        v = fetch8(c, q);
        bit_op(c, &m, m.reg, v, true, OW, a32);
        c->clk += CK(m.reg == 4 ? (m.mod == 3 ? 3 : 6) : (m.mod == 3 ? 6 : 8), m.reg == 4 ? 3 : m.mod == 3 ? 6 : 8);
        break;
    case 0xA4: case 0xA5: case 0xAC: case 0xAD: {   /* SHLD, SHRD */
        decode(c, q, &m, so, a32);
        unsigned n = (op & 1) ? R8(1) : fetch8(c, q);
        v = get_rm(c, &m, OW);
        set_rm(c, &m, shiftd(c, op < 0xA8, v, R32(m.reg), n, OW), OW);
        c->clk += CK(m.mod == 3 ? 3 : 7, (op & 1) ? (m.mod == 3 ? 3 : 4) : (m.mod == 3 ? 2 : 3));
        break;
    }
    case 0xAF:                                      /* IMUL r, r/m */
        decode(c, q, &m, so, a32);
        v = get_rm(c, &m, OW);
        reg_set(c, m.reg, imul2(c, reg_get(c, m.reg, OW), v, OW), OW);
        c->clk += mul_clocks(v, true, OW) + CK(m.mod != 3 ? 3 : 0, 4);
        break;
    case 0xB2: case 0xB4: case 0xB5: {              /* LSS, LFS, LGS */
        decode(c, q, &m, so, a32);
        if (m.mod == 3) {
            undefined(c);
        }
        v = rdw(c, m.seg, m.off, OW);
        uint16_t sel = rd16(c, m.seg, a32 ? m.off + (o32 ? 4 : 2) : (m.off + (o32 ? 4 : 2)) & 0xFFFF);
        load_seg(c, op == 0xB2 ? SS : op == 0xB4 ? FS : GS, sel);
        reg_set(c, m.reg, v, OW);
        if (op == 0xB2) {
            c->inhibit = true;
        }
        c->clk += CK(PE(c) && !VM86(c) ? 22 : 7, 6);
        break;
    }
    case 0xB6: case 0xB7: case 0xBE: case 0xBF: {   /* MOVZX, MOVSX */
        decode(c, q, &m, so, a32);
        const int sw = op & 1;      /* the source: byte or word */
        v = get_rm(c, &m, sw);
        if (op >= 0xBE) {
            v = sw ? (uint32_t)(int32_t)(int16_t)v : (uint32_t)(int32_t)(int8_t)v;
        }
        reg_set(c, m.reg, v, OW);
        c->clk += CK(m.mod == 3 ? 3 : 6, 3);
        break;
    }
    case 0xBC: case 0xBD: {                         /* BSF, BSR */
        decode(c, q, &m, so, a32);
        v = get_rm(c, &m, OW);
        materialize(c);
        if (v == 0) {
            c->eflags |= ZF;        /* (the destination as it was) */
        } else {
            c->eflags &= ~(uint32_t)ZF;
            reg_set(c, m.reg, op == 0xBC ? (uint32_t)__builtin_ctz(v) : 31u - (uint32_t)__builtin_clz(v), OW);
        }
        /* 10 + 3n: n the bits scanned (from bit 0, from the top); the
         * 486's BSF 6 + n, BSR 6 + 3n, 6 for none
         */
        if (c->i486) {
            c->clk += v == 0 ? 6 : op == 0xBC ? 6 + __builtin_ctz(v) :
                      6 + 3 * ((o32 ? 31 : 15) - (31 - __builtin_clz(v)));
        } else {
            c->clk += 10 + 3 * (v == 0 ? (o32 ? 32 : 16) :
                                op == 0xBC ? __builtin_ctz(v) : (o32 ? 31 : 15) - (31 - __builtin_clz(v)));
        }
        break;
    }
    default:
        undefined(c);
    }
}

/* The 386's prefetch queue (16 bytes): the bus fetches code (4 bytes a
 * transfer, the SX 2) in the time the instruction leaves it (its clocks
 * less its data transfers'), the first transfer after data in another DRAM
 * page a miss; an instruction whose bytes aren't there yet waits for them.
 * A jump empties it. In quarter clocks.
 */
static INLINE void queue_time(x86_t *c, uint32_t ip, int32_t t0)
{
    if (c->flush | c->ip_set) {
        c->bank = 0;
        c->dram_page = ~0u;         /* (the target's first fetch: another page) */
        return;
    }
    int cost = (int)(c->eip - ip) * c->q_per;
    const uint32_t page = (c->seg[CS].base + c->eip) >> c->dram_bits;
    if (page != c->dram_page) {
        cost += 4 * (c->ws_miss - c->ws_hit);
        c->dram_page = page;
    }
    int avail = c->bank + 4 * (c->clk - t0 - (int32_t)c->busy);
    if (avail < cost) {
        c->clk += (cost - avail + 3) >> 2;
        avail = cost;
    }
    avail -= cost;
    c->bank = (int16_t)(avail > c->q_cap ? c->q_cap : avail);
}

/* One instruction from q (at EIP): EIP past it at the end, unless it set it */
static INLINE void execute(x86_t *c, code_t *q)
{
    const uint32_t ip = EIP(q);
    const int32_t t0 = c->clk;
    c->eip0 = ip;
    c->esp0 = ESP;
    c->ip_set = false;
    c->flush = false;
    c->busy = 0;
    execute_op(c, q);
    if (LIKELY(!c->ip_set)) {
        c->eip = EIP(q);
    }
    if (c->i486) {
        code_time(c, ip, c->ip_set || c->flush ? ip : c->eip - 1);
    } else {
        queue_time(c, ip, t0);
    }
}

/* ---- Running ---- */

static void take_interrupt(x86_t *c)
{
    c->bank = 0;
    c->halted = false;
    c->eip0 = c->eip;
    c->esp0 = ESP;
    c->ext = true;
    if (c->nmi) {
        uint32_t t = int_clk(c, CK(50, 30));
        c->nmi = false;
        interrupt(c, 2);
        c->clk += t;
    } else {
        uint32_t t = int_clk(c, CK(61, 36));    /* (with the acknowledge) */
        uint8_t vector = c->bus.inta(c->bus.ctx);
        interrupt(c, vector);
        c->clk += t;
    }
    c->ext = false;
}

/* A fault left the instruction: back to its start and ESP, then its
 * interrupt; a fault while taking it the double fault, a third a shutdown
 */
static void deliver_fault(x86_t *c)
{
    c->sv = 0;
    c->eip = c->eip0;
    ESP = c->esp0;
    int vector = c->fault_vector;
    if (c->faulting >= 2) {
        c->faulting = 0;
        c->ext = false;
        if (c->bus.shutdown) {
            c->bus.shutdown(c->bus.ctx, c);
        } else {
            c->stuck = true;
            c->halted = true;
        }
        return;
    }
    bool has_error = c->fault_has_error;
    uint16_t error = c->fault_error;
    if (c->faulting == 1) {
        vector = 8;
        has_error = PE(c);
        error = 0;
    }
    c->faulting++;
    c->ext = true;
    uint32_t t = int_clk(c, CK(37, 30));    /* (as INT n: the instruction's own are lost) */
    c->bank = 0;                    /* (the queue empty at the handler) */
    if (PE(c)) {
        pm_interrupt(c, (uint8_t)vector, false, has_error, error);
    } else {
        interrupt(c, (uint8_t)vector);
    }
    c->clk += t;
    c->ext = false;
    c->faulting = 0;
}

#if EMUDBG_ENABLED
#define DEBUGGER_ON(c)  ((c)->dbg_map != NULL)
#else
#define DEBUGGER_ON(c)  0
#endif

static INLINE void run_body(x86_t *c)
{
    code_t q;
    uint32_t n = 0;
    code_start(c, &q, c->eip);
    while (LIKELY(c->clk < c->budget)) {
        c->run_n = n;
        bool trace = false;
        if (UNLIKELY(c->lines | (c->eflags & TF) | DEBUGGER_ON(c))) {
            if (c->inhibit) {
                c->inhibit = false;
            } else if ((c->nmi || (c->intr && (c->eflags & IF))) && !c->stuck) {
                take_interrupt(c);
                n++;
                code_start(c, &q, c->eip);
                continue;
            }
            if (c->halted) {
                c->clk = c->budget;
                break;
            }
#if EMUDBG_ENABLED
            if (c->dbg_map != NULL) {
                uint32_t lin = (c->seg[CS].base + c->eip) & c->addr_mask;
                if (emudbg_map24(c->dbg_map, lin)) {
                    emudbg_hit((emudbg_cpu_t *)c->dbg, lin);
                    code_start(c, &q, c->eip);
                }
            }
#endif
            trace = c->eflags & TF;
        }
#ifdef X86_HOST_HOOK
        x86_host_hook(c);
#endif
        execute(c, &q);
        n++;
        if (UNLIKELY(trace) && !c->inhibit) {
            c->eip0 = c->eip;
            c->esp0 = ESP;
            interrupt(c, 1);
            c->clk += CK(50, 30);
            n++;
        }
        if (UNLIKELY(c->resync)) {
            code_start(c, &q, c->eip);
        }
    }
    c->insns += n;
}

/* (Not X86_HOT: beside the 286's loop it overflows the P4's internal RAM;
 * the speed step decides what of it goes there)
 */
static NOINLINE void run_386(x86_t *c)
{
    run_body(c);
}

int32_t x386_run(x86_t *c, int32_t clocks)
{
    c->budget = clocks;
    c->clk = 0;
    c->in_run = true;
    c->run_n = 0;
    if (setjmp(c->fault_jmp)) {
        c->insns += c->run_n + 1;   /* (the loop's count, lost with its locals; the faulting one) */
        c->run_n = 0;
        deliver_fault(c);
    }
    run_386(c);
    c->in_run = false;
    int32_t ran = c->clk;
    if (c->i486) {
        bus_rebase(c, ran);
    }
    c->cycles += (uint64_t)ran;
    c->clk = c->budget = 0;
    return ran;
}

static NOINLINE void step_one(x86_t *c)
{
    code_t q;
    code_start(c, &q, c->eip);
    execute(c, &q);
}

int32_t x386_step(x86_t *c)
{
    c->clk = c->budget = 0;
    c->single = true;
    c->in_run = true;
    if (setjmp(c->fault_jmp)) {
        deliver_fault(c);
    } else {
        step_one(c);
    }
    int32_t t = c->clk;
    if (c->i486) {
        bus_rebase(c, t);
    }
    c->single = false;
    c->in_run = false;
    c->clk = 0;
    c->cycles += (uint64_t)t;
    c->insns++;
    return t;
}

/* ---- Outside ---- */

void x386_init(x86_t *c)
{
    if (!c->tlb) {
        c->tlb = calloc(TLB_N, sizeof(tlb_t));
    }
    c->i486 = X86_IS486(c->model);
    c->eflags_ext = !c->i486 ? 0 : c->model == X86_80486DX2 ? X86_AC | X86_ID : X86_AC;
    if (c->i486 && !c->cache) {
        c->cache = calloc(1, sizeof(cache_t));
    }
}

/* The BIOS's accesses: the supervisor's */
uint8_t x386_read8(x86_t *c, uint32_t addr)
{
    SV_BEGIN;
    uint8_t v = mem_rd8(c, addr);
    SV_END;
    return v;
}

uint16_t x386_read16(x86_t *c, uint32_t addr)
{
    SV_BEGIN;
    uint16_t v = mem_rd16(c, addr);
    SV_END;
    return v;
}

void x386_write8(x86_t *c, uint32_t addr, uint8_t v)
{
    SV_BEGIN;
    mem_wr8(c, addr, v);
    SV_END;
}

void x386_write16(x86_t *c, uint32_t addr, uint16_t v)
{
    SV_BEGIN;
    mem_wr16(c, addr, v);
    SV_END;
}

/* A linear address's physical one without side effects (no fault, no A
 * or D bits): false where no page is
 */
static bool quiet_xlate(const x86_t *c, uint32_t addr, uint32_t *pa)
{
    if (c->cr0 & X86_CR0_PG) {
        uint32_t pde_at = ((c->cr3 & ~0xFFFu) + ((addr >> 22) << 2)) & c->addr_mask;
        uintptr_t e = page_entry(c, pde_at);
        if (e & X86_NO_READ) {
            return false;
        }
        const uint8_t *p = (const uint8_t *)(e & ~(uintptr_t)0xFFF) + (pde_at & 0xFFF);
        uint32_t pde = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        if (!(pde & PTE_P)) {
            return false;
        }
        uint32_t pte_at = ((pde & ~0xFFFu) + (((addr >> 12) & 0x3FF) << 2)) & c->addr_mask;
        e = page_entry(c, pte_at);
        if (e & X86_NO_READ) {
            return false;
        }
        p = (const uint8_t *)(e & ~(uintptr_t)0xFFF) + (pte_at & 0xFFF);
        uint32_t pte = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
        if (!(pte & PTE_P)) {
            return false;
        }
        addr = (pte & ~0xFFFu) | (addr & 0xFFF);
    }
    *pa = addr & c->addr_mask;
    return true;
}

/* Without side effects: no fault, no A or D bits (0xFF where nothing is) */
uint8_t x386_peek8(const x86_t *c, uint32_t addr)
{
    uint32_t pa;
    if (!quiet_xlate(c, addr, &pa)) {
        return 0xFF;
    }
    uintptr_t e = page_entry(c, pa);
    if (e & X86_NO_READ) {
        return 0xFF;
    }
    return ((const uint8_t *)(e & ~(uintptr_t)0xFFF))[pa & 0xFFF];
}

/* The same for a write, into memory alone (not ROM, not the bus's) */
bool x386_poke8(x86_t *c, uint32_t addr, uint8_t v)
{
    uint32_t pa;
    if (!quiet_xlate(c, addr, &pa)) {
        return false;
    }
    uintptr_t e = page_entry(c, pa);
    if (e & X86_NO_WRITE) {
        return false;
    }
    ((uint8_t *)(e & ~(uintptr_t)0xFFF))[pa & 0xFFF] = v;
    return true;
}

void x386_reset(x86_t *c)
{
    for (int s = 0; s < 6; s++) {
        x86_seg_t *g = &c->seg[s];
        g->sel = 0;
        g->base = 0;
        g->rlo = g->wlo = 0;
        g->rhi = g->whi = 0xFFFF;
        g->access = 0x93;
        g->big = false;
        seg_stale(g);
    }
    c->seg[CS].sel = 0xF000;
    c->seg[CS].base = 0xFFFF0000;
    c->eip = 0xFFF0;
    c->eflags = 0x0002;
    c->lf_op = 0;
    c->ac_armed = false;
    if (c->i486) {
        c->cr0 = X86_CR0_CD | X86_CR0_NW | X86_CR0_ET;     /* (the cache off: the BIOS turns it on) */
    } else {
        c->cr0 = 0x7FFFFFE0 | (c->has_fpu ? X86_CR0_ET : 0);    /* ET: the 387 found on ERROR# */
    }
    c->cr2 = c->cr3 = 0;
    memset(c->dr, 0, sizeof(c->dr));
    c->dr[6] = 0xFFFF0FF0;
    c->dr[7] = 0x400;
    /* DX after reset: the component and revision (a 386DX D1: 0308; SX
     * 2308; the 486s family 4: the DX model 0, the SX 2, the DX2 3)
     */
    static const uint16_t signature[3] = { 0x0402, 0x0422, 0x0435 };
    EDX = c->i486 ? signature[c->model - X86_80486] : c->model == X86_80386SX ? 0x2308 : 0x0308;
    if (c->i486) {
        cache_clear(c);
        c->bus_free = 0;
        memset(c->wb, 0, sizeof(c->wb));
        c->wb_i = 0;
    }
}

void x386_load_seg(x86_t *c, int s, uint16_t sel)
{
    if (PE(c) && !VM86(c) && !c->in_run) {
        pm_quiet_load_seg(c, s, sel);
        return;
    }
    load_seg(c, s, sel);
}

void x386_flush(x86_t *c)
{
    tlb_flush(c);
    for (int s = 0; s < 6; s++) {
        seg_stale(&c->seg[s]);
    }
}

uint32_t x386_read32(x86_t *c, uint32_t addr)
{
    return mem_rd32(c, addr);
}

void x386_write32(x86_t *c, uint32_t addr, uint32_t v)
{
    mem_wr32(c, addr, v);
}

#endif
