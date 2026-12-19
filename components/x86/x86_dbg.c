/*
 * The x86 for the debugger (emudbg.h): addresses are linear (CS:IP as the
 * CPU forms it, 24 bits), so breakpoints, the memory view and the
 * disassembly work across segments. Registers: the eight general ones,
 * the segment registers, IP, FLAGS, the 286's MSW; PC (CS:IP, linear: the
 * address the debugger stops at, written as IP in the current CS) and SSP
 * (SS:SP, linear: the stack view's) worked out from them; the clocks; the
 * coprocessor's control, status and tag words and its stack registers
 * ST0-ST7 as floats (empty without a coprocessor).
 *
 * The 386 and 486 (emudbg_arch_x86_32): 32-bit addresses (linear: CS:EIP
 * through the segment's base, the descriptor's in protected mode, the
 * page tables in the memory view), EAX to ESP, the six segment registers,
 * EIP, EFLAGS (the 486's AC and ID among its bits), CR0, CR2 and CR3 (read
 * only), PC (CS:EIP) and SSP (SS:ESP, or SS:SP on a 16-bit stack), the
 * clocks and the coprocessor's; the disassembly in the code segment's size
 * (its D bit).
 */
#include <string.h>
#include "x86.h"
#include "x87.h"
#include "emudbg.h"

static const emudbg_reg_t s_regs[] = {
    { "AX", 16, 0, NULL }, { "BX", 16, 0, NULL }, { "CX", 16, 0, NULL }, { "DX", 16, 0, NULL },
    { "SI", 16, 0, NULL }, { "DI", 16, 0, NULL }, { "BP", 16, 0, NULL }, { "SP", 16, 0, NULL },
    { "CS", 16, 0, NULL }, { "DS", 16, 0, NULL }, { "ES", 16, 0, NULL }, { "SS", 16, 0, NULL },
    { "IP", 16, 0, NULL },
    { "FLAGS", 16, EMUDBG_REG_FLAGS, "-N--ODITSZ-A-P-C" },
    { "MSW", 16, 0, NULL },
    { "PC", 24, EMUDBG_REG_PC, NULL },
    { "SSP", 24, EMUDBG_REG_SP | EMUDBG_REG_RO, NULL },
    { "clocks", 32, EMUDBG_REG_RO, NULL },
    { "FCW", 16, 0, NULL }, { "FSW", 16, 0, NULL }, { "FTW", 16, 0, NULL },
    { "ST0", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST1", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
    { "ST2", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST3", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
    { "ST4", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST5", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
    { "ST6", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST7", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
};

enum { R_AX, R_BX, R_CX, R_DX, R_SI, R_DI, R_BP, R_SP, R_CS, R_DS, R_ES, R_SS, R_IP, R_FLAGS, R_MSW, R_PC,
       R_SSP, R_CLOCKS, R_FCW, R_FSW, R_FTW, R_ST0 };

/* Our order against the CPU's (AX CX DX BX SP BP SI DI, ES CS SS DS) */
static const uint8_t s_gpr[8] = { X86_AX, X86_BX, X86_CX, X86_DX, X86_SI, X86_DI, X86_BP, X86_SP };
static const uint8_t s_seg[4] = { X86_CS, X86_DS, X86_ES, X86_SS };

static uint32_t linear(const x86_t *c, int seg, uint16_t off)
{
    return (c->seg[seg].base + off) & c->addr_mask;
}

static uint32_t get_reg(emudbg_cpu_t *cpu, int reg)
{
    const x86_t *c = cpu->core;
    if (reg <= R_SP) {
        return c->r.w[s_gpr[reg] << 1];
    }
    if (reg <= R_SS) {
        return c->seg[s_seg[reg - R_CS]].sel;
    }
    switch (reg) {
    case R_IP: return c->ip;
    case R_FLAGS: return x86_get_flags(c);
    case R_MSW: return c->msw;
    case R_PC: return linear(c, X86_CS, c->ip);
    case R_SSP: return linear(c, X86_SS, c->r.w[(X86_SP) << 1]);
    case R_CLOCKS: return (uint32_t)(c->cycles + (uint64_t)(int64_t)c->clk);
    case R_FCW: return c->has_fpu ? c->fpu.cw : 0;
    case R_FSW: return c->has_fpu ? c->fpu.sw : 0;
    case R_FTW: return c->has_fpu ? c->fpu.tw : 0xFFFF;
    default: {
        /* ST(i): the physical register TOP + i */
        int p = (((c->fpu.sw >> 11) & 7) + reg - R_ST0) & 7;
        if (!c->has_fpu || ((c->fpu.tw >> (2 * p)) & 3) == 3) {
            return EMUDBG_FLOAT_EMPTY;
        }
        float v = (float)x87_to_double(c->fpu.st[p]);
        uint32_t bits;
        memcpy(&bits, &v, sizeof(bits));
        return bits;
    }
    }
}

static void set_reg(emudbg_cpu_t *cpu, int reg, uint32_t v)
{
    x86_t *c = cpu->core;
    if (reg <= R_SP) {
        c->r.w[s_gpr[reg] << 1] = (uint16_t)v;
    } else if (reg <= R_SS) {
        x86_load_seg(c, s_seg[reg - R_CS], (uint16_t)v);
    } else if (reg == R_IP) {
        c->ip = (uint16_t)v;
    } else if (reg == R_FLAGS) {
        x86_set_flags(c, (uint16_t)v);
    } else if (reg == R_MSW) {
        c->msw = (uint16_t)((c->msw & X86_MSW_PE) | (v & 0xFFFE));     /* PE can't be cleared */
    } else if (reg == R_PC) {
        c->ip = (uint16_t)(v - c->seg[X86_CS].base);                    /* in the current CS */
    } else if (reg == R_FCW && c->has_fpu) {
        c->fpu.cw = (uint16_t)v;
    } else if (reg == R_FSW && c->has_fpu) {
        c->fpu.sw = (uint16_t)v;
    } else if (reg == R_FTW && c->has_fpu) {
        c->fpu.tw = (uint16_t)v;
    }
}

static uint8_t peek(emudbg_cpu_t *cpu, uint32_t addr)
{
    return x86_peek8(cpu->core, addr);
}

static void poke(emudbg_cpu_t *cpu, uint32_t addr, uint8_t v)
{
    x86_poke8(cpu->core, addr, v);
}

static int disassemble(emudbg_cpu_t *cpu, uint32_t addr, char *buf, int len)
{
    const x86_t *c = cpu->core;
    uint8_t bytes[16];
    for (int i = 0; i < 16; i++) {
        bytes[i] = x86_peek8(c, addr + (uint32_t)i);
    }
    /* jump targets as offsets in the current code segment */
    return x86_disassemble_bytes(c->model, bytes, (uint16_t)(addr - c->seg[X86_CS].base), buf, len);
}

static emudbg_insn_t insn(emudbg_cpu_t *cpu, uint32_t addr)
{
    const x86_t *c = cpu->core;
    uint8_t op = x86_peek8(c, addr);
    for (int i = 0; i < 8 && ((op & 0xE7) == 0x26 || (op & 0xFC) == 0xF0); i++) {
        op = x86_peek8(c, ++addr);  /* past the prefixes */
    }
    switch (op) {
    case 0xE8: case 0x9A:                           /* CALL near, far */
    case 0xCC: case 0xCD: case 0xCE:                /* INT 3, INT n, INTO */
        return EMUDBG_INSN_CALL;
    case 0xFF: {
        uint8_t reg = (x86_peek8(c, addr + 1) >> 3) & 7;
        return reg == 2 || reg == 3 ? EMUDBG_INSN_CALL : EMUDBG_INSN_OTHER;
    }
    case 0xC2: case 0xC3: case 0xCA: case 0xCB: case 0xCF:  /* RET, RETF, IRET */
        return EMUDBG_INSN_RETURN;
    default:
        return EMUDBG_INSN_OTHER;
    }
}

/* The hardware interrupts' handlers: IRQ 0-7 (vectors 08h-0Fh) and on the
 * AT 8-15 (70h-77h), from the vector table
 */
static int interrupts(emudbg_cpu_t *cpu, uint32_t *entries, int max)
{
    const x86_t *c = cpu->core;
    int n = 0;
    for (int i = 0; i < 16 && n < max; i++) {
        if (i >= 8 && c->model < X86_80286) {
            break;
        }
        uint32_t v = c->idtr.base + (uint32_t)(i < 8 ? 0x08 + i : 0x70 + i - 8) * 4;
        uint16_t off = (uint16_t)(x86_peek8(c, v) | x86_peek8(c, v + 1) << 8);
        uint16_t seg = (uint16_t)(x86_peek8(c, v + 2) | x86_peek8(c, v + 3) << 8);
        entries[n++] = (((uint32_t)seg << 4) + off) & c->addr_mask;
    }
    return n;
}

static uint32_t stack(emudbg_cpu_t *cpu)
{
    const x86_t *c = cpu->core;
    return linear(c, X86_SS, c->r.w[(X86_SP) << 1]);
}

static void set_map(emudbg_cpu_t *cpu, const uint8_t *map)
{
    x86_t *c = cpu->core;
    c->dbg = cpu;
    c->dbg_map = map;
}

/* ---- The 386 and 486 ---- */

static const emudbg_reg_t s_regs32[] = {
    { "EAX", 32, 0, NULL }, { "EBX", 32, 0, NULL }, { "ECX", 32, 0, NULL }, { "EDX", 32, 0, NULL },
    { "ESI", 32, 0, NULL }, { "EDI", 32, 0, NULL }, { "EBP", 32, 0, NULL }, { "ESP", 32, 0, NULL },
    { "CS", 16, 0, NULL }, { "DS", 16, 0, NULL }, { "ES", 16, 0, NULL }, { "SS", 16, 0, NULL },
    { "FS", 16, 0, NULL }, { "GS", 16, 0, NULL },
    { "EIP", 32, 0, NULL },
    { "EFLAGS", 32, EMUDBG_REG_FLAGS, "----------I--AVR-N--ODITSZ-A-P-C" },
    { "CR0", 32, EMUDBG_REG_RO, NULL }, { "CR2", 32, EMUDBG_REG_RO, NULL }, { "CR3", 32, EMUDBG_REG_RO, NULL },
    { "PC", 32, EMUDBG_REG_PC, NULL },
    { "SSP", 32, EMUDBG_REG_SP | EMUDBG_REG_RO, NULL },
    { "clocks", 32, EMUDBG_REG_RO, NULL },
    { "FCW", 16, 0, NULL }, { "FSW", 16, 0, NULL }, { "FTW", 16, 0, NULL },
    { "ST0", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST1", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
    { "ST2", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST3", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
    { "ST4", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST5", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
    { "ST6", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL }, { "ST7", 32, EMUDBG_REG_FLOAT | EMUDBG_REG_RO, NULL },
};

enum { E_EAX, E_ESP = 7, E_CS, E_DS, E_ES, E_SS, E_FS, E_GS, E_EIP, E_EFLAGS, E_CR0, E_CR2, E_CR3, E_PC, E_SSP,
       E_CLOCKS, E_FCW, E_FSW, E_FTW, E_ST0 };

static const uint8_t s_seg32[6] = { X86_CS, X86_DS, X86_ES, X86_SS, X86_FS, X86_GS };

static uint32_t linear32(const x86_t *c, int seg, uint32_t off)
{
    return (c->seg[seg].base + off) & c->addr_mask;
}

/* SS:ESP, or SS:SP on a 16-bit stack (its B bit) */
static uint32_t stack32(emudbg_cpu_t *cpu)
{
    const x86_t *c = cpu->core;
    return linear32(c, X86_SS, c->seg[X86_SS].big ? c->r.d[X86_SP] : c->r.w[X86_SP << 1]);
}

static uint32_t get_reg32(emudbg_cpu_t *cpu, int reg)
{
    const x86_t *c = cpu->core;
    if (reg <= E_ESP) {
        return c->r.d[s_gpr[reg]];
    }
    if (reg <= E_GS) {
        return c->seg[s_seg32[reg - E_CS]].sel;
    }
    switch (reg) {
    case E_EIP: return c->eip;
    case E_EFLAGS: return x86_get_eflags(c);
    case E_CR0: return c->cr0;
    case E_CR2: return c->cr2;
    case E_CR3: return c->cr3;
    case E_PC: return linear32(c, X86_CS, c->eip);
    case E_SSP: return stack32(cpu);
    case E_CLOCKS: return get_reg(cpu, R_CLOCKS);
    default: return get_reg(cpu, reg - E_FCW + R_FCW);  /* (the coprocessor's, in the same order) */
    }
}

static void set_reg32(emudbg_cpu_t *cpu, int reg, uint32_t v)
{
    x86_t *c = cpu->core;
    if (reg <= E_ESP) {
        c->r.d[s_gpr[reg]] = v;
    } else if (reg <= E_GS) {
        x86_load_seg(c, s_seg32[reg - E_CS], (uint16_t)v);
    } else if (reg == E_EIP) {
        c->eip = c->seg[X86_CS].big ? v : (uint16_t)v;
    } else if (reg == E_EFLAGS) {
        x86_set_eflags(c, v);
    } else if (reg == E_PC) {
        uint32_t ip = v - c->seg[X86_CS].base;      /* in the current CS */
        c->eip = c->seg[X86_CS].big ? ip : (uint16_t)ip;
    } else if (reg >= E_FCW && reg <= E_FTW) {
        set_reg(cpu, reg - E_FCW + R_FCW, v);
    }
}

static int disassemble32(emudbg_cpu_t *cpu, uint32_t addr, char *buf, int len)
{
    const x86_t *c = cpu->core;
    uint8_t bytes[16];
    for (int i = 0; i < 16; i++) {
        bytes[i] = x86_peek8(c, addr + (uint32_t)i);
    }
    /* jump targets as offsets in the current code segment, in its size */
    return x86_disassemble_code(c->model, bytes, addr - c->seg[X86_CS].base, c->seg[X86_CS].big, buf, len);
}

static emudbg_insn_t insn32(emudbg_cpu_t *cpu, uint32_t addr)
{
    const x86_t *c = cpu->core;
    uint8_t op = x86_peek8(c, addr);
    for (int i = 0; i < 14 && ((op & 0xE7) == 0x26 || (op & 0xFC) == 0xF0 || (op & 0xFC) == 0x64); i++) {
        op = x86_peek8(c, ++addr);  /* past the prefixes (the 386's FS, GS, 66h, 67h too) */
    }
    switch (op) {
    case 0xE8: case 0x9A:
    case 0xCC: case 0xCD: case 0xCE:
        return EMUDBG_INSN_CALL;
    case 0xFF: {
        uint8_t reg = (x86_peek8(c, addr + 1) >> 3) & 7;
        return reg == 2 || reg == 3 ? EMUDBG_INSN_CALL : EMUDBG_INSN_OTHER;
    }
    case 0xC2: case 0xC3: case 0xCA: case 0xCB: case 0xCF:
        return EMUDBG_INSN_RETURN;
    default:
        return EMUDBG_INSN_OTHER;
    }
}

/* In protected mode and V86 the handlers through the IDT's gates (their
 * code segments' bases from the GDT or LDT); in real mode the vector table
 */
static int interrupts32(emudbg_cpu_t *cpu, uint32_t *entries, int max)
{
    const x86_t *c = cpu->core;
    if (!(c->cr0 & X86_CR0_PE)) {
        return interrupts(cpu, entries, max);
    }
#define PEEK16(a) ((uint16_t)(x86_peek8(c, (a)) | x86_peek8(c, (a) + 1) << 8))
    int n = 0;
    for (int i = 0; i < 16 && n < max; i++) {
        uint32_t g = c->idtr.base + (uint32_t)(i < 8 ? 0x08 + i : 0x70 + i - 8) * 8;
        uint8_t type = x86_peek8(c, g + 5) & 0x1F;
        if (type != 0x06 && type != 0x07 && type != 0x0E && type != 0x0F) {
            continue;               /* (a task gate: no address to give) */
        }
        uint32_t off = PEEK16(g) | (type >= 0x0E ? (uint32_t)PEEK16(g + 6) << 16 : 0);
        uint16_t sel = PEEK16(g + 2);
        uint32_t table = (sel & 4) ? c->ldtr.base : c->gdtr.base, d = table + (sel & ~7u);
        uint32_t base = PEEK16(d + 2) | (uint32_t)x86_peek8(c, d + 4) << 16 | (uint32_t)x86_peek8(c, d + 7) << 24;
        entries[n++] = base + off;
    }
#undef PEEK16
    return n;
}

const emudbg_arch_t emudbg_arch_x86_32 = {
    .arch = "x86",
    .addr_bits = 32,
    .regs = s_regs32,
    .reg_count = sizeof(s_regs32) / sizeof(s_regs32[0]),
    .get_reg = get_reg32,
    .set_reg = set_reg32,
    .peek = peek,
    .poke = poke,
    .disassemble = disassemble32,
    .insn = insn32,
    .interrupts = interrupts32,
    .stack = stack32,
    .set_map = set_map,
};

const emudbg_arch_t emudbg_arch_x86 = {
    .arch = "x86",
    .addr_bits = 24,
    .regs = s_regs,
    .reg_count = sizeof(s_regs) / sizeof(s_regs[0]),
    .get_reg = get_reg,
    .set_reg = set_reg,
    .peek = peek,
    .poke = poke,
    .disassemble = disassemble,
    .insn = insn,
    .interrupts = interrupts,
    .stack = stack,
    .set_map = set_map,
};
