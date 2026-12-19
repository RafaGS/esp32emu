/*
 * x86 disassembler (the 8086's and the 286's instructions; the 386's and
 * 486's in 16- or 32-bit code: operand and address sizes, SIB, FS, GS,
 * their 0F instructions), DOS DEBUG style: "MOV AX,[BX+SI+12]", "ADD BYTE
 * PTR [0100],05", "JZ 0123"; 32-bit forms "MOV EAX,[EBX+ECX*4+00000010]",
 * "JMP 0040123C"
 */
#include <stdio.h>
#include <string.h>
#include "x86.h"

typedef struct {
    const uint8_t *bytes;
    int pos, max;
    uint32_t off;                   /* the instruction's offset */
    bool i286, i386, i486;
    bool o32, a32;                  /* the instruction's operand and address size (the 386's) */
    const char *seg;                /* override, "ES" ... or NULL */
    char *out;
    int len, n;
} dis_t;

static const char *const reg8[] = { "AL", "CL", "DL", "BL", "AH", "CH", "DH", "BH" };
static const char *const reg16[] = { "AX", "CX", "DX", "BX", "SP", "BP", "SI", "DI" };
static const char *const reg32[] = { "EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI" };
static const char *const sreg[] = { "ES", "CS", "SS", "DS", "FS", "GS", "??", "??" };
static const char *const alu[] = { "ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP" };
static const char *const shifts[] = { "ROL", "ROR", "RCL", "RCR", "SHL", "SHR", "SETMO", "SAR" };
static const char *const grp3[] = { "TEST", "TEST", "NOT", "NEG", "MUL", "IMUL", "DIV", "IDIV" };
static const char *const jcc[] = {
    "JO", "JNO", "JB", "JNB", "JZ", "JNZ", "JBE", "JA", "JS", "JNS", "JPE", "JPO", "JL", "JGE", "JLE", "JG"
};
static const char *const bases[] = { "BX+SI", "BX+DI", "BP+SI", "BP+DI", "SI", "DI", "BP", "BX" };

static uint8_t b8(dis_t *d)
{
    return d->pos < d->max ? d->bytes[d->pos++] : 0;
}

static uint16_t b16(dis_t *d)
{
    uint16_t lo = b8(d);
    return lo | b8(d) << 8;
}

static uint32_t b32(dis_t *d)
{
    uint32_t lo = b16(d);
    return lo | (uint32_t)b16(d) << 16;
}

/* A register by the operand size: 16 or 32 bits */
static const char *regw(const dis_t *d, int r)
{
    return d->o32 ? reg32[r] : reg16[r];
}

static void put(dis_t *d, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#include <stdarg.h>
static void put(dis_t *d, const char *fmt, ...)
{
    if (d->n >= d->len) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(d->out + d->n, (size_t)(d->len - d->n), fmt, ap);
    va_end(ap);
    if (k > 0) {
        d->n += k;
        if (d->n > d->len) {
            d->n = d->len;
        }
    }
}

typedef struct {
    int mod, reg, rm;
    uint16_t disp;
    /* 32-bit addresses: the SIB's base (-1 none), index (-1 none), scale */
    int base, index, scale;
    uint32_t disp32;
} mrm_t;

static mrm_t modrm(dis_t *d)
{
    mrm_t m;
    uint8_t b = b8(d);
    m.mod = b >> 6;
    m.reg = (b >> 3) & 7;
    m.rm = b & 7;
    m.disp = 0;
    m.disp32 = 0;
    m.base = m.index = -1;
    m.scale = 0;
    if (d->a32 && m.mod != 3) {
        m.base = m.rm;
        if (m.rm == 4) {
            uint8_t sib = b8(d);
            m.scale = sib >> 6;
            m.index = (sib >> 3) & 7;
            m.base = sib & 7;
            if (m.index == 4) {
                m.index = -1;
            }
            if (m.base == 5 && m.mod == 0) {
                m.base = -1;
                m.disp32 = b32(d);
            }
        } else if (m.rm == 5 && m.mod == 0) {
            m.base = -1;
            m.disp32 = b32(d);
        }
        if (m.mod == 1) {
            m.disp32 = (uint32_t)(int32_t)(int8_t)b8(d);
        } else if (m.mod == 2) {
            m.disp32 = b32(d);
        }
        return m;
    }
    if (m.mod == 1) {
        m.disp = (uint16_t)(int8_t)b8(d);
    } else if (m.mod == 2 || (m.mod == 0 && m.rm == 6)) {
        m.disp = b16(d);
    }
    return m;
}

/* The r/m operand; w: 0 a byte, 1 the operand size, 2 a word, 3 a
 * doubleword; size: 0 none, 1 BYTE PTR, 2 WORD PTR (DWORD PTR with 32-bit
 * operands), 3 DWORD PTR, 4 QWORD, 5 TBYTE (when ambiguous), 6 WORD PTR
 * whatever the operand size
 */
static void rm_op(dis_t *d, const mrm_t *m, int w, int size)
{
    if (m->mod == 3) {
        put(d, "%s", w == 0 ? reg8[m->rm] : w == 2 ? reg16[m->rm] : w == 3 ? reg32[m->rm] : regw(d, m->rm));
        return;
    }
    static const char *const sizes[] = { "", "BYTE PTR ", "WORD PTR ", "DWORD PTR ", "QWORD PTR ", "TBYTE PTR ",
                                         "WORD PTR " };
    put(d, "%s", sizes[size == 2 && d->o32 ? 3 : size]);
    if (d->seg) {
        put(d, "%s:", d->seg);
    }
    if (d->a32) {
        put(d, "[");
        bool any = false;
        if (m->base >= 0) {
            put(d, "%s", reg32[m->base]);
            any = true;
        }
        if (m->index >= 0) {
            put(d, any ? "+%s" : "%s", reg32[m->index]);
            if (m->scale) {
                put(d, "*%d", 1 << m->scale);
            }
            any = true;
        }
        if (!any) {
            put(d, "%08X", (unsigned)m->disp32);
        } else if (m->mod == 1) {
            int8_t v = (int8_t)m->disp32;
            put(d, "%c%02X", v < 0 ? '-' : '+', v < 0 ? -v : v);
        } else if (m->mod == 2 || (m->base < 0 && m->disp32)) {
            put(d, "+%08X", (unsigned)m->disp32);
        }
        put(d, "]");
        return;
    }
    if (m->mod == 0 && m->rm == 6) {
        put(d, "[%04X]", m->disp);
    } else if (m->mod == 0) {
        put(d, "[%s]", bases[m->rm]);
    } else if (m->mod == 1) {
        int8_t v = (int8_t)m->disp;
        put(d, "[%s%c%02X]", bases[m->rm], v < 0 ? '-' : '+', v < 0 ? -v : v);
    } else {
        put(d, "[%s+%04X]", bases[m->rm], m->disp);
    }
}

static void mnem(dis_t *d, const char *name)
{
    put(d, "%-7s ", name);
}

static void rel(dis_t *d, int len_after, int32_t delta)
{
    uint32_t to = d->off + (uint32_t)len_after + (uint32_t)delta;
    if (d->o32) {
        put(d, "%08X", (unsigned)to);
    } else {
        put(d, "%04X", (uint16_t)to);
    }
}

/* An immediate of the operand size */
static void immw(dis_t *d)
{
    if (d->o32) {
        put(d, "%08X", (unsigned)b32(d));
    } else {
        put(d, "%04X", b16(d));
    }
}

/* The coprocessor's instructions (ESC: D8-DF), as Intel names them (the
 * no-wait forms FN...: a WAIT before them is an instruction of its own)
 */
static void esc(dis_t *d, uint8_t op)
{
    static const char *const arith[] = { "FADD", "FMUL", "FCOM", "FCOMP", "FSUB", "FSUBR", "FDIV", "FDIVR" };
    static const char *const iarith[] = { "FIADD", "FIMUL", "FICOM", "FICOMP", "FISUB", "FISUBR", "FIDIV", "FIDIVR" };
    static const char *const mem[8][8] = {
        { 0 },
        { "FLD", NULL, "FST", "FSTP", "FLDENV", "FLDCW", "FNSTENV", "FNSTCW" },
        { 0 },
        { "FILD", NULL, "FIST", "FISTP", NULL, "FLD", NULL, "FSTP" },
        { 0 },
        { "FLD", NULL, "FST", "FSTP", "FRSTOR", NULL, "FNSAVE", "FNSTSW" },
        { 0 },
        { "FILD", NULL, "FIST", "FISTP", "FBLD", "FILD", "FBSTP", "FISTP" },
    };
    /* 2 WORD, 3 DWORD, 4 QWORD, 5 TBYTE, 0 none */
    static const uint8_t mem_size[8][8] = {
        { 3, 3, 3, 3, 3, 3, 3, 3 }, { 3, 0, 3, 3, 0, 2, 0, 2 }, { 3, 3, 3, 3, 3, 3, 3, 3 },
        { 3, 0, 3, 3, 0, 5, 0, 5 }, { 4, 4, 4, 4, 4, 4, 4, 4 }, { 4, 0, 4, 4, 0, 0, 0, 2 },
        { 2, 2, 2, 2, 2, 2, 2, 2 }, { 2, 0, 2, 2, 5, 4, 5, 4 },
    };
    mrm_t m = modrm(d);
    int g = op & 7;
    if (m.mod != 3) {
        const char *name = (g & 1) ? mem[g][m.reg] : (g == 0 || g == 4) ? arith[m.reg] : iarith[m.reg];
        if (name == NULL) {
            mnem(d, "ESC");
            put(d, "%02X,", g << 3 | m.reg);
            rm_op(d, &m, 1, 0);
            return;
        }
        mnem(d, name);
        rm_op(d, &m, 1, mem_size[g][m.reg] == 2 ? 6 : mem_size[g][m.reg]);
        return;
    }
    static const char *const d9[4][8] = {
        { "FCHS", "FABS", NULL, NULL, "FTST", "FXAM", NULL, NULL },
        { "FLD1", "FLDL2T", "FLDL2E", "FLDPI", "FLDLG2", "FLDLN2", "FLDZ", NULL },
        { "F2XM1", "FYL2X", "FPTAN", "FPATAN", "FXTRACT", "FPREM1", "FDECSTP", "FINCSTP" },
        { "FPREM", "FYL2XP1", "FSQRT", "FSINCOS", "FRNDINT", "FSCALE", "FSIN", "FCOS" },
    };
    static const char *const db[] = { "FNENI", "FNDISI", "FNCLEX", "FNINIT", "FSETPM", NULL, NULL, NULL };
    /* DC and DE: the destination ST(i), SUB/SUBR and DIV/DIVR named the other way round */
    static const char *const dc[] = { "FADD", "FMUL", "FCOM", "FCOMP", "FSUBR", "FSUB", "FDIVR", "FDIV" };
    static const char *const de[] = { "FADDP", "FMULP", "FCOMP", NULL, "FSUBRP", "FSUBP", "FDIVRP", "FDIVP" };
    static const char *const dd[] = { "FFREE", "FXCH", "FST", "FSTP", "FUCOM", "FUCOMP", NULL, NULL };
    const char *name = NULL;
    int form = 0;                   /* 0 none, 1 ST(i), 2 ST,ST(i), 3 ST(i),ST */
    switch (g) {
    case 0: name = arith[m.reg]; form = m.reg == 2 || m.reg == 3 ? 1 : 2; break;
    case 1:
        if (m.reg == 0) { name = "FLD"; form = 1; }
        else if (m.reg == 1) { name = "FXCH"; form = 1; }
        else if (m.reg == 2 && m.rm == 0) { name = "FNOP"; }
        else if (m.reg >= 4) { name = d9[m.reg - 4][m.rm]; }
        break;
    case 3: name = m.reg == 4 ? db[m.rm] : NULL; break;
    case 4: name = dc[m.reg]; form = m.reg == 2 || m.reg == 3 ? 1 : 3; break;
    case 5: name = dd[m.reg]; form = 1; break;
    case 6:
        if (m.reg == 3) { name = m.rm == 1 ? "FCOMPP" : NULL; }
        else { name = de[m.reg]; form = m.reg == 2 ? 1 : 3; }
        break;
    case 7: name = m.reg == 4 && m.rm == 0 ? "FNSTSW" : NULL; break;
    default: break;
    }
    if (name == NULL) {
        mnem(d, "ESC");
        put(d, "%02X,ST(%d)", g << 3 | m.reg, m.rm);
        return;
    }
    if (g == 7) {
        mnem(d, name);
        put(d, "AX");
        return;
    }
    if (form == 0) {
        put(d, "%s", name);
        return;
    }
    mnem(d, name);
    put(d, form == 1 ? "ST(%d)" : form == 2 ? "ST,ST(%d)" : "ST(%d),ST", m.rm);
}

/* The 386's and 486's 0F instructions (the 286's: group 6 and 7, LAR, LSL,
 * LOADALL, CLTS)
 */
static void decode_0f(dis_t *d)
{
    uint8_t op = b8(d);
    mrm_t m;
    switch (op) {
    case 0x00: {
        static const char *const g6[] = { "SLDT", "STR", "LLDT", "LTR", "VERR", "VERW", "???", "???" };
        m = modrm(d);
        mnem(d, g6[m.reg]);
        rm_op(d, &m, m.reg < 2 ? 1 : 2, 0);
        return;
    }
    case 0x01: {
        static const char *const g7[] = { "SGDT", "SIDT", "LGDT", "LIDT", "SMSW", "???", "LMSW", "INVLPG" };
        m = modrm(d);
        mnem(d, m.reg == 7 && !d->i486 ? "???" : g7[m.reg]);
        rm_op(d, &m, m.reg == 4 ? 1 : 2, 0);
        return;
    }
    case 0x02: case 0x03:
        m = modrm(d);
        mnem(d, op == 0x02 ? "LAR" : "LSL");
        put(d, "%s,", regw(d, m.reg));
        rm_op(d, &m, 2, 0);
        return;
    case 0x05:
        if (!d->i386) {
            mnem(d, "LOADALL");
            return;
        }
        break;
    case 0x06:
        mnem(d, "CLTS");
        return;
    case 0x08: case 0x09:
        if (d->i486) {
            mnem(d, op == 0x08 ? "INVD" : "WBINVD");
            return;
        }
        break;
    default:
        break;
    }
    if (!d->i386) {
        mnem(d, "DB");
        put(d, "0F,%02X", op);
        return;
    }
    switch (op) {
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x26: {
        static const char *const kind[] = { "CR", "DR", "CR", "DR", "TR", "", "TR" };
        uint8_t b = b8(d);          /* (always registers, whatever the mod bits) */
        mnem(d, "MOV");
        if (op & 2) {
            put(d, "%s%d,%s", kind[op - 0x20], (b >> 3) & 7, reg32[b & 7]);
        } else {
            put(d, "%s,%s%d", reg32[b & 7], kind[op - 0x20], (b >> 3) & 7);
        }
        return;
    }
    case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
    case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
        int32_t v = d->o32 ? (int32_t)b32(d) : (int16_t)b16(d);
        mnem(d, jcc[op & 0x0F]);
        rel(d, d->pos, v);
        return;
    }
    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
    case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F: {
        char name[8];
        snprintf(name, sizeof(name), "SET%s", jcc[op & 0x0F] + 1);
        m = modrm(d);
        mnem(d, name);
        rm_op(d, &m, 0, 1);
        return;
    }
    case 0xA0: case 0xA8: mnem(d, "PUSH"); put(d, "%s", op == 0xA0 ? "FS" : "GS"); return;
    case 0xA1: case 0xA9: mnem(d, "POP"); put(d, "%s", op == 0xA1 ? "FS" : "GS"); return;
    case 0xA2:
        if (d->i486) {
            mnem(d, "CPUID");
            return;
        }
        break;
    case 0xA3: case 0xAB: case 0xB3: case 0xBB: {
        static const char *const bt[] = { "BT", "BTS", "BTR", "BTC" };
        m = modrm(d);
        mnem(d, bt[(op >> 3) & 3]);
        rm_op(d, &m, 1, 0);
        put(d, ",%s", regw(d, m.reg));
        return;
    }
    case 0xA4: case 0xA5: case 0xAC: case 0xAD:
        m = modrm(d);
        mnem(d, op < 0xA8 ? "SHLD" : "SHRD");
        rm_op(d, &m, 1, 0);
        put(d, ",%s,", regw(d, m.reg));
        if (op & 1) {
            put(d, "CL");
        } else {
            put(d, "%02X", b8(d));
        }
        return;
    case 0xAF:
        m = modrm(d);
        mnem(d, "IMUL");
        put(d, "%s,", regw(d, m.reg));
        rm_op(d, &m, 1, 0);
        return;
    case 0xB0: case 0xB1: case 0xC0: case 0xC1:
        if (d->i486) {
            m = modrm(d);
            mnem(d, op < 0xC0 ? "CMPXCHG" : "XADD");
            rm_op(d, &m, op & 1, 0);
            put(d, ",%s", op & 1 ? regw(d, m.reg) : reg8[m.reg]);
            return;
        }
        break;
    case 0xB2: case 0xB4: case 0xB5:
        m = modrm(d);
        mnem(d, op == 0xB2 ? "LSS" : op == 0xB4 ? "LFS" : "LGS");
        put(d, "%s,", regw(d, m.reg));
        rm_op(d, &m, 1, 0);
        return;
    case 0xB6: case 0xB7: case 0xBE: case 0xBF:
        m = modrm(d);
        mnem(d, op < 0xB8 ? "MOVZX" : "MOVSX");
        put(d, "%s,", regw(d, m.reg));
        rm_op(d, &m, op & 1 ? 2 : 0, op & 1 ? 6 : 1);
        return;
    case 0xBA: {
        static const char *const bt[] = { "BT", "BTS", "BTR", "BTC" };
        m = modrm(d);
        if (m.reg < 4) {
            break;
        }
        mnem(d, bt[m.reg - 4]);
        rm_op(d, &m, 1, 2);
        put(d, ",%02X", b8(d));
        return;
    }
    case 0xBC: case 0xBD:
        m = modrm(d);
        mnem(d, op == 0xBC ? "BSF" : "BSR");
        put(d, "%s,", regw(d, m.reg));
        rm_op(d, &m, 1, 0);
        return;
    case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF:
        if (d->i486) {
            mnem(d, "BSWAP");
            put(d, "%s", regw(d, op & 7));
            return;
        }
        break;
    default:
        break;
    }
    mnem(d, "DB");
    put(d, "0F,%02X", op);
}

static int decode(dis_t *d)
{
    const char *rep = NULL;
    const bool code32 = d->o32;
    uint8_t op;
    for (;;) {
        op = b8(d);
        if ((op & 0xE7) == 0x26) {
            d->seg = sreg[(op >> 3) & 3];
        } else if (d->i386 && (op == 0x64 || op == 0x65)) {
            d->seg = sreg[op - 0x60];
        } else if (d->i386 && op == 0x66) {
            d->o32 = !code32;
        } else if (d->i386 && op == 0x67) {
            d->a32 = !code32;
        } else if (op == 0xF0 || (op == 0xF1 && !d->i286)) {
            put(d, "LOCK ");
        } else if (op == 0xF2) {
            rep = "REPNZ ";
        } else if (op == 0xF3) {
            rep = "REPZ ";
        } else {
            break;
        }
        if (d->pos >= d->max) {
            break;
        }
    }
    mrm_t m;
    if (op < 0x40 && (op & 7) < 6) {
        mnem(d, alu[op >> 3]);
        switch (op & 7) {
        case 0: m = modrm(d); rm_op(d, &m, 0, 0); put(d, ",%s", reg8[m.reg]); break;
        case 1: m = modrm(d); rm_op(d, &m, 1, 0); put(d, ",%s", regw(d, m.reg)); break;
        case 2: m = modrm(d); put(d, "%s,", reg8[m.reg]); rm_op(d, &m, 0, 0); break;
        case 3: m = modrm(d); put(d, "%s,", regw(d, m.reg)); rm_op(d, &m, 1, 0); break;
        case 4: put(d, "AL,%02X", b8(d)); break;
        default: put(d, "%s,", regw(d, 0)); immw(d); break;
        }
        return d->pos;
    }
    switch (op) {
    case 0x06: case 0x0E: case 0x16: case 0x1E: mnem(d, "PUSH"); put(d, "%s", sreg[op >> 3]); break;
    case 0x07: case 0x17: case 0x1F: mnem(d, "POP"); put(d, "%s", sreg[op >> 3]); break;
    case 0x0F:
        if (!d->i286) {
            mnem(d, "POP");
            put(d, "CS");
            break;
        }
        decode_0f(d);
        break;
    case 0x27: mnem(d, "DAA"); break;
    case 0x2F: mnem(d, "DAS"); break;
    case 0x37: mnem(d, "AAA"); break;
    case 0x3F: mnem(d, "AAS"); break;
    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
        mnem(d, "INC"); put(d, "%s", regw(d, op & 7)); break;
    case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F:
        mnem(d, "DEC"); put(d, "%s", regw(d, op & 7)); break;
    case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
        mnem(d, "PUSH"); put(d, "%s", regw(d, op & 7)); break;
    case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
        mnem(d, "POP"); put(d, "%s", regw(d, op & 7)); break;
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
    case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        if (!d->i286) {
            int8_t v = (int8_t)b8(d);
            mnem(d, jcc[op & 0x0F]);
            rel(d, d->pos, v);
            break;
        }
        switch (op) {
        case 0x60: mnem(d, d->o32 ? "PUSHAD" : "PUSHA"); break;
        case 0x61: mnem(d, d->o32 ? "POPAD" : "POPA"); break;
        case 0x62: m = modrm(d); mnem(d, "BOUND"); put(d, "%s,", regw(d, m.reg)); rm_op(d, &m, 1, 0); break;
        case 0x63: m = modrm(d); mnem(d, "ARPL"); rm_op(d, &m, 2, 0); put(d, ",%s", reg16[m.reg]); break;
        case 0x68: mnem(d, "PUSH"); immw(d); break;
        case 0x6A: mnem(d, "PUSH"); put(d, "%02X", b8(d)); break;
        case 0x69: case 0x6B:
            m = modrm(d);
            mnem(d, "IMUL");
            put(d, "%s,", regw(d, m.reg));
            rm_op(d, &m, 1, 0);
            if (op == 0x69) {
                put(d, ",");
                immw(d);
            } else {
                put(d, ",%02X", b8(d));
            }
            break;
        case 0x6C: put(d, "%s", rep ? rep : ""); mnem(d, "INSB"); break;
        case 0x6D: put(d, "%s", rep ? rep : ""); mnem(d, d->o32 ? "INSD" : "INSW"); break;
        case 0x6E: put(d, "%s", rep ? rep : ""); mnem(d, "OUTSB"); break;
        case 0x6F: put(d, "%s", rep ? rep : ""); mnem(d, d->o32 ? "OUTSD" : "OUTSW"); break;
        default: mnem(d, "DB"); put(d, "%02X", op); break;
        }
        break;
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
    case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
        int8_t v = (int8_t)b8(d);
        mnem(d, jcc[op & 0x0F]);
        rel(d, d->pos, v);
        break;
    }
    case 0x80: case 0x82: m = modrm(d); mnem(d, alu[m.reg]); rm_op(d, &m, 0, 1); put(d, ",%02X", b8(d)); break;
    case 0x81: m = modrm(d); mnem(d, alu[m.reg]); rm_op(d, &m, 1, 2); put(d, ","); immw(d); break;
    case 0x83: {
        m = modrm(d);
        mnem(d, alu[m.reg]);
        rm_op(d, &m, 1, 2);
        int8_t v = (int8_t)b8(d);
        put(d, ",%c%02X", v < 0 ? '-' : '+', v < 0 ? -v : v);
        break;
    }
    case 0x84: m = modrm(d); mnem(d, "TEST"); rm_op(d, &m, 0, 0); put(d, ",%s", reg8[m.reg]); break;
    case 0x85: m = modrm(d); mnem(d, "TEST"); rm_op(d, &m, 1, 0); put(d, ",%s", regw(d, m.reg)); break;
    case 0x86: m = modrm(d); mnem(d, "XCHG"); rm_op(d, &m, 0, 0); put(d, ",%s", reg8[m.reg]); break;
    case 0x87: m = modrm(d); mnem(d, "XCHG"); rm_op(d, &m, 1, 0); put(d, ",%s", regw(d, m.reg)); break;
    case 0x88: m = modrm(d); mnem(d, "MOV"); rm_op(d, &m, 0, 0); put(d, ",%s", reg8[m.reg]); break;
    case 0x89: m = modrm(d); mnem(d, "MOV"); rm_op(d, &m, 1, 0); put(d, ",%s", regw(d, m.reg)); break;
    case 0x8A: m = modrm(d); mnem(d, "MOV"); put(d, "%s,", reg8[m.reg]); rm_op(d, &m, 0, 0); break;
    case 0x8B: m = modrm(d); mnem(d, "MOV"); put(d, "%s,", regw(d, m.reg)); rm_op(d, &m, 1, 0); break;
    case 0x8C:
        m = modrm(d);
        mnem(d, "MOV");
        rm_op(d, &m, 1, 0);
        put(d, ",%s", sreg[d->i386 ? m.reg : m.reg & 3]);
        break;
    case 0x8D: m = modrm(d); mnem(d, "LEA"); put(d, "%s,", regw(d, m.reg)); rm_op(d, &m, 1, 0); break;
    case 0x8E:
        m = modrm(d);
        mnem(d, "MOV");
        put(d, "%s,", sreg[d->i386 ? m.reg : m.reg & 3]);
        rm_op(d, &m, 2, 0);
        break;
    case 0x8F: m = modrm(d); mnem(d, "POP"); rm_op(d, &m, 1, 2); break;
    case 0x90: mnem(d, "NOP"); break;
    case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
        mnem(d, "XCHG"); put(d, "%s,%s", regw(d, 0), regw(d, op & 7)); break;
    case 0x98: mnem(d, d->o32 ? "CWDE" : "CBW"); break;
    case 0x99: mnem(d, d->o32 ? "CDQ" : "CWD"); break;
    case 0x9A: case 0xEA: {
        uint32_t o = d->o32 ? b32(d) : b16(d);
        mnem(d, op == 0x9A ? "CALL" : "JMP");
        put(d, d->o32 ? "%04X:%08X" : "%04X:%04X", b16(d), (unsigned)o);
        break;
    }
    case 0x9B: mnem(d, "WAIT"); break;
    case 0x9C: mnem(d, d->o32 ? "PUSHFD" : "PUSHF"); break;
    case 0x9D: mnem(d, d->o32 ? "POPFD" : "POPF"); break;
    case 0x9E: mnem(d, "SAHF"); break;
    case 0x9F: mnem(d, "LAHF"); break;
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
        char at[16];
        if (d->a32) {
            snprintf(at, sizeof(at), "[%08X]", (unsigned)b32(d));
        } else {
            snprintf(at, sizeof(at), "[%04X]", b16(d));
        }
        const char *r = op & 1 ? regw(d, 0) : "AL";
        mnem(d, "MOV");
        if (op < 0xA2) {
            put(d, "%s,%s%s%s", r, d->seg ? d->seg : "", d->seg ? ":" : "", at);
        } else {
            put(d, "%s%s%s,%s", d->seg ? d->seg : "", d->seg ? ":" : "", at, r);
        }
        break;
    }
    case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF: {
        static const char *const s[] = { "MOVSB", "MOVSW", "CMPSB", "CMPSW", "", "", "STOSB", "STOSW",
                                         "LODSB", "LODSW", "SCASB", "SCASW" };
        static const char *const s32[] = { "MOVSB", "MOVSD", "CMPSB", "CMPSD", "", "", "STOSB", "STOSD",
                                           "LODSB", "LODSD", "SCASB", "SCASD" };
        if (rep) {
            put(d, "%s", (op & 0xF6) == 0xA6 || rep[3] == 'N' ? rep : "REP ");
        }
        mnem(d, (d->o32 ? s32 : s)[op - 0xA4]);
        if (d->seg) {
            put(d, "%s:", d->seg);
        }
        break;
    }
    case 0xA8: mnem(d, "TEST"); put(d, "AL,%02X", b8(d)); break;
    case 0xA9: mnem(d, "TEST"); put(d, "%s,", regw(d, 0)); immw(d); break;
    case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
        mnem(d, "MOV"); put(d, "%s,%02X", reg8[op & 7], b8(d)); break;
    case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF:
        mnem(d, "MOV"); put(d, "%s,", regw(d, op & 7)); immw(d); break;
    case 0xC0: case 0xC1:
        if (d->i286) {
            m = modrm(d);
            mnem(d, m.reg == 6 ? "SAL" : shifts[m.reg]);
            rm_op(d, &m, op & 1, op & 1 ? 2 : 1);
            put(d, ",%02X", b8(d));
            break;
        }
        op += 2;
        /* fall through */
    case 0xC2: case 0xC3:
        mnem(d, "RET");
        if (op == 0xC2) {
            put(d, "%04X", b16(d));
        }
        break;
    case 0xC4: m = modrm(d); mnem(d, "LES"); put(d, "%s,", regw(d, m.reg)); rm_op(d, &m, 1, 0); break;
    case 0xC5: m = modrm(d); mnem(d, "LDS"); put(d, "%s,", regw(d, m.reg)); rm_op(d, &m, 1, 0); break;
    case 0xC6: m = modrm(d); mnem(d, "MOV"); rm_op(d, &m, 0, 1); put(d, ",%02X", b8(d)); break;
    case 0xC7: m = modrm(d); mnem(d, "MOV"); rm_op(d, &m, 1, 2); put(d, ","); immw(d); break;
    case 0xC8: case 0xC9:
        if (d->i286) {
            if (op == 0xC8) {
                uint16_t size = b16(d);
                mnem(d, "ENTER");
                put(d, "%04X,%02X", size, b8(d));
            } else {
                mnem(d, "LEAVE");
            }
            break;
        }
        op += 2;
        /* fall through */
    case 0xCA: case 0xCB:
        mnem(d, "RETF");
        if (op == 0xCA) {
            put(d, "%04X", b16(d));
        }
        break;
    case 0xCC: mnem(d, "INT"); put(d, "3"); break;
    case 0xCD: mnem(d, "INT"); put(d, "%02X", b8(d)); break;
    case 0xCE: mnem(d, "INTO"); break;
    case 0xCF: mnem(d, d->o32 ? "IRETD" : "IRET"); break;
    case 0xD0: case 0xD1: case 0xD2: case 0xD3:
        m = modrm(d);
        mnem(d, m.reg == 6 && d->i286 ? "SAL" : shifts[m.reg]);
        rm_op(d, &m, op & 1, op & 1 ? 2 : 1);
        put(d, op < 0xD2 ? ",1" : ",CL");
        break;
    case 0xD4: mnem(d, "AAM"); { uint8_t v = b8(d); if (v != 10) put(d, "%02X", v); } break;
    case 0xD5: mnem(d, "AAD"); { uint8_t v = b8(d); if (v != 10) put(d, "%02X", v); } break;
    case 0xD6: mnem(d, "SALC"); break;
    case 0xD7: mnem(d, "XLAT"); break;
    case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
        esc(d, op);
        break;
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: {
        static const char *const l[] = { "LOOPNZ", "LOOPZ", "LOOP", "JCXZ" };
        int8_t v = (int8_t)b8(d);
        mnem(d, op == 0xE3 && d->a32 ? "JECXZ" : l[op & 3]);
        rel(d, d->pos, v);
        break;
    }
    case 0xE4: mnem(d, "IN"); put(d, "AL,%02X", b8(d)); break;
    case 0xE5: mnem(d, "IN"); put(d, "%s,%02X", regw(d, 0), b8(d)); break;
    case 0xE6: mnem(d, "OUT"); put(d, "%02X,AL", b8(d)); break;
    case 0xE7: mnem(d, "OUT"); put(d, "%02X,%s", b8(d), regw(d, 0)); break;
    case 0xE8: case 0xE9: {
        int32_t v = d->o32 ? (int32_t)b32(d) : (int16_t)b16(d);
        mnem(d, op == 0xE8 ? "CALL" : "JMP");
        rel(d, d->pos, v);
        break;
    }
    case 0xEB: { int8_t v = (int8_t)b8(d); mnem(d, "JMP"); rel(d, d->pos, v); break; }
    case 0xEC: mnem(d, "IN"); put(d, "AL,DX"); break;
    case 0xED: mnem(d, "IN"); put(d, "%s,DX", regw(d, 0)); break;
    case 0xEE: mnem(d, "OUT"); put(d, "DX,AL"); break;
    case 0xEF: mnem(d, "OUT"); put(d, "DX,%s", regw(d, 0)); break;
    case 0xF4: mnem(d, "HLT"); break;
    case 0xF5: mnem(d, "CMC"); break;
    case 0xF6: case 0xF7:
        m = modrm(d);
        mnem(d, grp3[m.reg]);
        rm_op(d, &m, op & 1, op & 1 ? 2 : 1);
        if (m.reg < 2) {
            if (op & 1) {
                put(d, ",");
                immw(d);
            } else {
                put(d, ",%02X", b8(d));
            }
        }
        break;
    case 0xF8: mnem(d, "CLC"); break;
    case 0xF9: mnem(d, "STC"); break;
    case 0xFA: mnem(d, "CLI"); break;
    case 0xFB: mnem(d, "STI"); break;
    case 0xFC: mnem(d, "CLD"); break;
    case 0xFD: mnem(d, "STD"); break;
    case 0xFE:
        if (d->pos < d->max && d->bytes[d->pos] == 0x38) {
            d->pos++;
            mnem(d, "TRAP");            /* the BIOS's (only inside its ROM) */
            put(d, "%02X", b8(d));
            break;
        }
        m = modrm(d);
        mnem(d, m.reg == 0 ? "INC" : m.reg == 1 ? "DEC" : "???");
        rm_op(d, &m, 0, 1);
        break;
    case 0xFF:
        m = modrm(d);
        switch (m.reg) {
        case 0: mnem(d, "INC"); rm_op(d, &m, 1, 2); break;
        case 1: mnem(d, "DEC"); rm_op(d, &m, 1, 2); break;
        case 2: mnem(d, "CALL"); rm_op(d, &m, 1, 0); break;
        case 3: mnem(d, "CALL"); put(d, "FAR "); rm_op(d, &m, 1, 0); break;
        case 4: mnem(d, "JMP"); rm_op(d, &m, 1, 0); break;
        case 5: mnem(d, "JMP"); put(d, "FAR "); rm_op(d, &m, 1, 0); break;
        default: mnem(d, "PUSH"); rm_op(d, &m, 1, 2); break;
        }
        break;
    default:
        mnem(d, "DB");
        put(d, "%02X", op);
        break;
    }
    /* Trailing spaces of a bare mnemonic */
    while (d->n > 0 && d->out[d->n - 1] == ' ') {
        d->out[--d->n] = 0;
    }
    return d->pos;
}

int x86_disassemble_code(x86_model_t model, const uint8_t *bytes, uint32_t off, bool code32, char *buf, int len)
{
    dis_t d = { .bytes = bytes, .max = 16, .off = off, .i286 = model >= X86_80286, .i386 = model >= X86_80386,
                .i486 = X86_IS486(model), .o32 = code32, .a32 = code32, .out = buf, .len = len };
    if (len > 0) {
        buf[0] = 0;
    }
    return decode(&d);
}

int x86_disassemble_bytes(x86_model_t model, const uint8_t *bytes, uint16_t off, char *buf, int len)
{
    return x86_disassemble_code(model, bytes, off, false, buf, len);
}

int x86_disassemble(const x86_t *cpu, uint16_t seg, uint16_t off, char *buf, int len)
{
    uint8_t bytes[16];
    uint32_t base = (uint32_t)seg << 4;
    for (int i = 0; i < 16; i++) {
        bytes[i] = x86_peek8(cpu, base + (uint16_t)(off + i));
    }
    return x86_disassemble_bytes(cpu->model, bytes, off, buf, len);
}
