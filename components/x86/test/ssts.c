/*
 * The SingleStepTests suites for the 8088 and 8086 (github.com/
 * SingleStepTests, MIT; MOO files, fetched by `make data`):
 *
 *   build/ssts [-m 8088|8086|286|386|386sx] [-u] [-i] [-w] [-v] [-n N] [-t] file.MOO.gz ...
 *
 * The 386's (-m 386: its real-mode suite, a 386EX's): 32-bit registers
 * (RG32), FS, GS, CR0, CR3, DR6 and DR7; the undefined flags from the
 * files' RM32 masks, else 80386.csv's f_umask by opcode and group; the
 * flags an exception pushed compared through the same mask; tests in
 * revocation_list.txt skipped. -t: each opcode file's clocks against its
 * cycles (the 386EX's: a 16-bit bus, no wait states, each test from an
 * empty queue to the HLT after it, which takes ~14 of them), the mean
 * difference and the mean distance from it.
 *
 * Each test sets the registers and memory, runs one instruction with
 * x86_step() and compares registers, memory and flags (flags the
 * suite's metadata calls undefined are left out unless -u). Writes go
 * through the bus so that a write the test doesn't expect shows (-w: the
 * pages writable instead, the core's direct writes tested; stray writes not
 * seen then). -v prints
 * each failure, -n the first N failures of a file, -t compares the clocks
 * with the test's cycles (statistics only): the mean distance, and each
 * file's line "T <file> <cycles less clocks> <its mean distance> <tests>"
 * (the 286's tests each from a jump: its queue empty; most of them 8
 * short, the HALT after the instruction).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#include "x86.h"

#define RAM_SIZE    (1u << 24)      /* the 286's 16 MB (the 8088's 1 MB is its start) */

static uint8_t *ram;
static uintptr_t page[X86_PAGES];
static x86_t cpu;

static uint32_t written[256];
static uint8_t written_v[256];
static int written_n;

static uint8_t bus_read(void *ctx, uint32_t a)
{
    return ram[a & (RAM_SIZE - 1)];
}

static void bus_write(void *ctx, uint32_t a, uint8_t v)
{
    a &= RAM_SIZE - 1;
    ram[a] = v;
    if (written_n < 256) {
        written[written_n] = a;
        written_v[written_n++] = v;
    }
}

static uint8_t io_in(void *ctx, uint16_t port)
{
    return 0xFF;
}

static void io_out(void *ctx, uint16_t port, uint8_t v)
{
}

static uint8_t inta(void *ctx)
{
    return 0;
}

/* ---- The metadata's undefined flags ("F6.4 65323" lines from masks.py) ---- */

static uint16_t masks[256][9];      /* [opcode][reg + 1], [opcode][0] for the whole opcode */

static void load_masks(const char *path)
{
    for (int i = 0; i < 256; i++) {
        for (int j = 0; j < 9; j++) {
            masks[i][j] = 0xFFFF;
        }
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "no %s: all flags compared\n", path);
        return;
    }
    char key[16];
    unsigned mask;
    while (fscanf(f, "%15s %u", key, &mask) == 2) {
        unsigned op = (unsigned)strtoul(key, NULL, 16);
        int reg = key[2] == '.' ? key[3] - '0' + 1 : 0;
        if (op < 256) {
            masks[op][reg] = (uint16_t)mask;
        }
    }
    fclose(f);
}

/* ---- MOO files ---- */

static uint8_t *load_gz(const char *path, size_t *len)
{
    gzFile f = gzopen(path, "rb");
    if (!f) {
        return NULL;
    }
    size_t cap = 1 << 24, n = 0;
    uint8_t *buf = malloc(cap);
    int got;
    while ((got = gzread(f, buf + n, (unsigned)(cap - n))) > 0) {
        n += (size_t)got;
        if (n == cap) {
            cap *= 2;
            buf = realloc(buf, cap);
        }
    }
    gzclose(f);
    *len = n;
    return buf;
}

static uint32_t le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

/* The registers in the file's order */
enum { R_AX, R_BX, R_CX, R_DX, R_CS, R_SS, R_DS, R_ES, R_SP, R_BP, R_SI, R_DI, R_IP, R_FLAGS, R_COUNT };
static const char *const reg_names[R_COUNT] = {
    "ax", "bx", "cx", "dx", "cs", "ss", "ds", "es", "sp", "bp", "si", "di", "ip", "flags"
};

/* The 386's (RG32) in the file's order */
enum { E_CR0, E_CR3, E_EAX, E_EBX, E_ECX, E_EDX, E_ESI, E_EDI, E_EBP, E_ESP,
       E_CS, E_DS, E_ES, E_FS, E_GS, E_SS, E_EIP, E_EFLAGS, E_DR6, E_DR7, E_COUNT };
static const char *const reg32_names[E_COUNT] = {
    "cr0", "cr3", "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp",
    "cs", "ds", "es", "fs", "gs", "ss", "eip", "eflags", "dr6", "dr7"
};

typedef struct {
    uint16_t regs[R_COUNT];
    uint16_t have;                  /* registers present */
    uint32_t r32[E_COUNT];          /* the 386's */
    uint32_t have32;
    uint32_t m32[E_COUNT];          /* RM32: masks of the defined bits */
    uint32_t mhave32;
    const uint8_t *ram;             /* entries: 4-byte address, value */
    uint32_t ram_n;
} state_t;

typedef struct {
    char name[128];
    uint8_t bytes[16];
    int nbytes;
    state_t init, fina;
    uint32_t cycles;
    uint32_t idx;
    int exc;                        /* EXCP: the exception's number (-1: none) */
    uint32_t exc_flags;             /* and where it pushed the flags */
    uint8_t hash[20];
} test_t;

static void parse_state(const uint8_t *p, uint32_t len, state_t *s)
{
    memset(s, 0, sizeof(*s));
    const uint8_t *end = p + len;
    while (p + 8 <= end) {
        uint32_t clen = le32(p + 4);
        const uint8_t *d = p + 8;
        if (!memcmp(p, "RG32", 4) || !memcmp(p, "RM32", 4)) {
            bool mask = p[1] == 'M';
            uint32_t have = le32(d);
            const uint8_t *v = d + 4;
            for (int r = 0; r < E_COUNT; r++) {
                if (have & (1u << r)) {
                    (mask ? s->m32 : s->r32)[r] = le32(v);
                    v += 4;
                }
            }
            *(mask ? &s->mhave32 : &s->have32) = have;
        } else if (!memcmp(p, "REGS", 4)) {
            s->have = le16(d);
            const uint8_t *v = d + 2;
            for (int r = 0; r < R_COUNT; r++) {
                if (s->have & (1 << r)) {
                    s->regs[r] = le16(v);
                    v += 2;
                }
            }
        } else if (!memcmp(p, "RAM ", 4)) {
            s->ram_n = le32(d);
            s->ram = d + 4;
        }
        p = d + clen;
    }
}

static void parse_test(const uint8_t *p, uint32_t len, test_t *t)
{
    memset(t, 0, sizeof(*t));
    t->exc = -1;
    t->idx = le32(p);
    const uint8_t *end = p + len;
    p += 4;
    while (p + 8 <= end) {
        uint32_t clen = le32(p + 4);
        const uint8_t *d = p + 8;
        if (!memcmp(p, "NAME", 4)) {
            uint32_t n = le32(d);
            if (n > sizeof(t->name) - 1) {
                n = sizeof(t->name) - 1;
            }
            memcpy(t->name, d + 4, n);
        } else if (!memcmp(p, "BYTS", 4)) {
            t->nbytes = (int)le32(d);
            memcpy(t->bytes, d + 4, t->nbytes > 16 ? 16 : t->nbytes);
        } else if (!memcmp(p, "INIT", 4)) {
            parse_state(d, clen, &t->init);
        } else if (!memcmp(p, "FINA", 4)) {
            parse_state(d, clen, &t->fina);
        } else if (!memcmp(p, "CYCL", 4)) {
            t->cycles = le32(d);
        } else if (!memcmp(p, "EXCP", 4)) {
            t->exc = d[0];
            t->exc_flags = le32(d + 1);
        } else if (!memcmp(p, "HASH", 4)) {
            memcpy(t->hash, d, 20);
        }
        p = d + clen;
    }
}

/* ---- Running ---- */

static bool undefined_too, verbose, timing, writable;
static bool halt_after;             /* the 286 suite: IP is past a HLT after the instruction */
static bool skip_div_flags;         /* -i: the 286's flags pushed by DIV/IDIV/AAM's interrupt 0 */
static int show_first;
static long total, failed, time_n;
static double time_err;

static void set_regs(const uint16_t *r)
{
    X86_REG16(&cpu, X86_AX) = r[R_AX];
    X86_REG16(&cpu, X86_BX) = r[R_BX];
    X86_REG16(&cpu, X86_CX) = r[R_CX];
    X86_REG16(&cpu, X86_DX) = r[R_DX];
    X86_REG16(&cpu, X86_SP) = r[R_SP];
    X86_REG16(&cpu, X86_BP) = r[R_BP];
    X86_REG16(&cpu, X86_SI) = r[R_SI];
    X86_REG16(&cpu, X86_DI) = r[R_DI];
    x86_load_seg(&cpu, X86_CS, r[R_CS]);
    x86_load_seg(&cpu, X86_SS, r[R_SS]);
    x86_load_seg(&cpu, X86_DS, r[R_DS]);
    x86_load_seg(&cpu, X86_ES, r[R_ES]);
    cpu.ip = r[R_IP];
    x86_set_flags(&cpu, r[R_FLAGS]);
}

static void get_regs(uint16_t *r)
{
    r[R_AX] = X86_REG16(&cpu, X86_AX);
    r[R_BX] = X86_REG16(&cpu, X86_BX);
    r[R_CX] = X86_REG16(&cpu, X86_CX);
    r[R_DX] = X86_REG16(&cpu, X86_DX);
    r[R_SP] = X86_REG16(&cpu, X86_SP);
    r[R_BP] = X86_REG16(&cpu, X86_BP);
    r[R_SI] = X86_REG16(&cpu, X86_SI);
    r[R_DI] = X86_REG16(&cpu, X86_DI);
    r[R_CS] = cpu.seg[X86_CS].sel;
    r[R_SS] = cpu.seg[X86_SS].sel;
    r[R_DS] = cpu.seg[X86_DS].sel;
    r[R_ES] = cpu.seg[X86_ES].sel;
    r[R_IP] = cpu.ip;
    r[R_FLAGS] = x86_get_flags(&cpu);
}

/* The expected value at addr: the final state's, else the initial one's,
 * else 0 (memory starts clear); -1 if neither lists it
 */
static int expected_at(const test_t *t, uint32_t a, bool *listed)
{
    for (uint32_t i = 0; i < t->fina.ram_n; i++) {
        if (le32(t->fina.ram + 5 * i) == a) {
            *listed = true;
            return t->fina.ram[5 * i + 4];
        }
    }
    for (uint32_t i = 0; i < t->init.ram_n; i++) {
        if (le32(t->init.ram + 5 * i) == a) {
            *listed = true;
            return t->init.ram[5 * i + 4];
        }
    }
    *listed = false;
    return 0;
}

static double file_dsum, file_rsum;     /* -t: a file's cycles less clocks */
static long file_dn;
static int file_d[16384];

static bool run_test(const test_t *t, uint16_t flags_mask, char *why, size_t len)
{
    x86_reset(&cpu);
    for (uint32_t i = 0; i < t->init.ram_n; i++) {
        ram[le32(t->init.ram + 5 * i) & (RAM_SIZE - 1)] = t->init.ram[5 * i + 4];
    }
    set_regs(t->init.regs);
    written_n = 0;
    if (cpu.model == X86_80286) {
        cpu.bank = -1;              /* (each test from a jump: the queue empty) */
    }
    int32_t clocks = x86_step(&cpu);

    bool ok = true;
    size_t n = 0;
    why[0] = 0;
    int k = 0;
    while (k < t->nbytes && ((t->bytes[k] & 0xE7) == 0x26 || (t->bytes[k] & 0xFC) == 0xF0)) {
        k++;                        /* the prefixes */
    }
    uint16_t got[R_COUNT];
    get_regs(got);
    if (halt_after && !(k < t->nbytes && t->bytes[k] == 0xF4)) {
        got[R_IP]++;                /* past the HLT after the instruction (HLT itself: once) */
    }
    for (int r = 0; r < R_COUNT; r++) {
        uint16_t want = (t->fina.have & (1 << r)) ? t->fina.regs[r] : t->init.regs[r];
        uint16_t mask = r == R_FLAGS && !undefined_too ? flags_mask : 0xFFFF;
        if ((got[r] ^ want) & mask) {
            ok = false;
            n += (size_t)snprintf(why + n, n < len ? len - n : 0, " %s=%04X(want %04X)", reg_names[r], got[r], want);
        }
    }
    /* The 286's divide error: where the flags were pushed (undefined then) */
    uint32_t flags_at = ~0u;
    if (skip_div_flags) {
        int op = t->bytes[k], reg = k + 1 < t->nbytes ? (t->bytes[k + 1] >> 3) & 7 : 0;
        if (op == 0xD4 || ((op == 0xF6 || op == 0xF7) && reg >= 6)) {
            flags_at = ((uint32_t)t->init.regs[R_SS] << 4) + (uint16_t)(t->init.regs[R_SP] - 2);
        }
    }
    for (uint32_t i = 0; i < t->fina.ram_n; i++) {
        uint32_t a = le32(t->fina.ram + 5 * i);
        if (a == flags_at || a == flags_at + 1) {
            continue;
        }
        if (ram[a & (RAM_SIZE - 1)] != t->fina.ram[5 * i + 4]) {
            ok = false;
            n += (size_t)snprintf(why + n, n < len ? len - n : 0, " [%05X]=%02X(want %02X)", a,
                                  ram[a & (RAM_SIZE - 1)], t->fina.ram[5 * i + 4]);
        }
    }
    for (int i = 0; i < written_n; i++) {
        bool listed;
        int want = expected_at(t, written[i], &listed);
        if (!listed && written_v[i] != want) {
            ok = false;
            n += (size_t)snprintf(why + n, n < len ? len - n : 0, " stray write [%05X]=%02X", written[i], written_v[i]);
        }
    }
    if (timing && t->cycles) {
        time_err += abs((int)clocks - (int)t->cycles);
        time_n++;
        if (file_dn < (long)(sizeof(file_d) / sizeof(file_d[0]))) {
            file_d[file_dn++] = (int)t->cycles - clocks;
            file_dsum += (int)t->cycles - clocks;
            file_rsum += (int)t->cycles - clocks;
        }
    }

    /* Clear what the test touched */
    for (uint32_t i = 0; i < t->init.ram_n; i++) {
        ram[le32(t->init.ram + 5 * i) & (RAM_SIZE - 1)] = 0;
    }
    for (uint32_t i = 0; i < t->fina.ram_n; i++) {
        ram[le32(t->fina.ram + 5 * i) & (RAM_SIZE - 1)] = 0;
    }
    for (int i = 0; i < written_n; i++) {
        ram[written[i]] = 0;
    }
    return ok;
}

/* ---- The 386 ---- */

static bool is386;
static uint32_t file_m32[E_COUNT], file_mhave32;     /* a file's own RM32 */

/* 80386.csv's f_umask by opcode ("F7", "0FA0") and group (reg + 1, 0: all) */
#define CSV_MAX 512
static struct { char op[8]; int reg; uint32_t umask; } csv[CSV_MAX];
static int csv_n;

static void load_csv(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "no %s: all flags compared\n", path);
        return;
    }
    char line[1024];
    int col_ex = -1, col_umask = -1;
    while (fgets(line, sizeof(line), f) && csv_n < CSV_MAX) {
        char *fields[64];
        int n = 0;
        for (char *p = line; n < 64;) {
            fields[n++] = p;
            char *comma = strchr(p, ',');
            if (!comma) {
                break;
            }
            *comma = 0;
            p = comma + 1;
        }
        if (col_ex < 0) {
            for (int i = 0; i < n; i++) {
                if (!strcmp(fields[i], "ex")) col_ex = i;
                if (!strcmp(fields[i], "f_umask")) col_umask = i;
            }
            continue;
        }
        if (col_umask >= n || !fields[col_umask][0]) {
            continue;
        }
        snprintf(csv[csv_n].op, sizeof(csv[csv_n].op), "%s", fields[0]);
        csv[csv_n].reg = fields[col_ex][0] ? atoi(fields[col_ex]) + 1 : 0;
        csv[csv_n].umask = (uint32_t)strtoul(fields[col_umask], NULL, 0);
        csv_n++;
    }
    fclose(f);
}

/* The flags mask for a file "6766F7.6.MOO.gz": its opcode after the 66/67 prefixes */
static uint32_t csv_mask(const char *base)
{
    while ((base[0] == '6' && (base[1] == '6' || base[1] == '7'))) {
        base += 2;
    }
    char op[8];
    int n = 0;
    while (n < 7 && base[n] && base[n] != '.') {
        op[n] = base[n];
        n++;
    }
    op[n] = 0;
    int reg = base[n] == '.' && base[n + 1] >= '0' && base[n + 1] <= '7' ? base[n + 1] - '0' + 1 : 0;
    uint32_t any = 0xFFFFFFFF;
    for (int i = 0; i < csv_n; i++) {
        if (!strcmp(csv[i].op, op)) {
            if (csv[i].reg == reg) {
                return csv[i].umask | 0xFFFF0000;
            }
            if (csv[i].reg == 0) {
                any = csv[i].umask | 0xFFFF0000;
            }
        }
    }
    return any;
}

static uint8_t revoked[64][20];
static int revoked_n;

static void load_revoked(const char *path)
{
    FILE *f = fopen(path, "r");
    char hex[64];
    while (f && revoked_n < 64 && fscanf(f, "%63s", hex) == 1) {
        if (strlen(hex) != 40) {
            continue;
        }
        for (int i = 0; i < 20; i++) {
            unsigned b;
            sscanf(hex + 2 * i, "%2x", &b);
            revoked[revoked_n][i] = (uint8_t)b;
        }
        revoked_n++;
    }
    if (f) {
        fclose(f);
    }
}

static bool is_revoked(const test_t *t)
{
    for (int i = 0; i < revoked_n; i++) {
        if (!memcmp(revoked[i], t->hash, 20)) {
            return true;
        }
    }
    return false;
}

static void set_regs32(const uint32_t *r)
{
    static const int gpr[8] = { E_EAX, E_ECX, E_EDX, E_EBX, E_ESP, E_EBP, E_ESI, E_EDI };
    for (int i = 0; i < 8; i++) {
        cpu.r.d[i] = r[gpr[i]];
    }
    static const int segs[6][2] = { { X86_ES, E_ES }, { X86_CS, E_CS }, { X86_SS, E_SS },
                                    { X86_DS, E_DS }, { X86_FS, E_FS }, { X86_GS, E_GS } };
    for (int i = 0; i < 6; i++) {
        x86_load_seg(&cpu, segs[i][0], (uint16_t)r[segs[i][1]]);
    }
    cpu.cr0 = r[E_CR0];
    cpu.cr3 = r[E_CR3];
    cpu.dr[6] = r[E_DR6];
    cpu.dr[7] = r[E_DR7];
    cpu.eip = r[E_EIP];
    x86_set_eflags(&cpu, r[E_EFLAGS]);
}

static void get_regs32(uint32_t *r)
{
    static const int gpr[8] = { E_EAX, E_ECX, E_EDX, E_EBX, E_ESP, E_EBP, E_ESI, E_EDI };
    for (int i = 0; i < 8; i++) {
        r[gpr[i]] = cpu.r.d[i];
    }
    r[E_ES] = cpu.seg[X86_ES].sel;
    r[E_CS] = cpu.seg[X86_CS].sel;
    r[E_SS] = cpu.seg[X86_SS].sel;
    r[E_DS] = cpu.seg[X86_DS].sel;
    r[E_FS] = cpu.seg[X86_FS].sel;
    r[E_GS] = cpu.seg[X86_GS].sel;
    r[E_CR0] = cpu.cr0;
    r[E_CR3] = cpu.cr3;
    r[E_DR6] = cpu.dr[6];
    r[E_DR7] = cpu.dr[7];
    r[E_EIP] = cpu.eip;
    r[E_EFLAGS] = x86_get_eflags(&cpu);
}

static bool run_test386(const test_t *t, uint32_t flags_mask, char *why, size_t len)
{
    x86_reset(&cpu);
    for (uint32_t i = 0; i < t->init.ram_n; i++) {
        ram[le32(t->init.ram + 5 * i) & (RAM_SIZE - 1)] = t->init.ram[5 * i + 4];
    }
    set_regs32(t->init.r32);
    cpu.bank = 0;                   /* (each test from a jump: the queue empty) */
    cpu.dram_page = ~0u;
    written_n = 0;
    int32_t clocks = x86_step(&cpu);
    if (timing && t->cycles && file_dn < (long)(sizeof(file_d) / sizeof(file_d[0]))) {
        file_d[file_dn++] = (int)t->cycles - clocks;
        file_dsum += (int)t->cycles - clocks;
        /* less the empty queue's fetch on the 16-bit bus: 2 clocks a word
         * the instruction and its HLT span past a 1-byte instruction's
         */
        int odd = (int)(t->init.r32[E_EIP] & 1), span = t->nbytes;
        int words = (span + odd + 1) / 2, base = (2 + odd + 1) / 2;
        file_rsum += (int)t->cycles - clocks - 2 * (words - base);
    }

    bool ok = true;
    size_t n = 0;
    why[0] = 0;
    uint32_t got[E_COUNT];
    get_regs32(got);
    if (!cpu.halted) {
        /* The HLT after it: past CS's limit, its fetch faults (and the
         * handler's first byte is the HLT)
         */
        if (cpu.eip > cpu.seg[X86_CS].rhi) {
            x86_step(&cpu);
        }
        get_regs32(got);
        got[E_EIP]++;               /* past the HLT after the instruction (HLT itself: once) */
    }
    /* The flags: the bits the 386 has (18), less the undefined ones */
    uint32_t fmask = flags_mask & 0x0003FFFF;
    for (int r = 0; r < E_COUNT; r++) {
        uint32_t want = (t->fina.have32 & (1u << r)) ? t->fina.r32[r] : t->init.r32[r];
        uint32_t mask = r == E_EFLAGS ? (undefined_too ? 0x0003FFFF : fmask) :
                        (r >= E_CS && r <= E_SS) ? 0xFFFF : 0xFFFFFFFF;
        if (!undefined_too) {
            if (file_mhave32 & (1u << r)) {
                mask &= file_m32[r];
            }
            if (t->fina.mhave32 & (1u << r)) {
                mask &= t->fina.m32[r];
            }
        }
        if ((got[r] ^ want) & mask) {
            ok = false;
            n += (size_t)snprintf(why + n, n < len ? len - n : 0, " %s=%08X(want %08X)", reg32_names[r],
                                  got[r], want);
        }
    }
    for (uint32_t i = 0; i < t->fina.ram_n; i++) {
        uint32_t a = le32(t->fina.ram + 5 * i);
        uint8_t m = 0xFF;
        if (t->exc >= 0 && !undefined_too && (a == t->exc_flags || a == t->exc_flags + 1)) {
            m = (uint8_t)(fmask >> (a == t->exc_flags ? 0 : 8));     /* the pushed flags */
        }
        if ((ram[a & (RAM_SIZE - 1)] ^ t->fina.ram[5 * i + 4]) & m) {
            ok = false;
            n += (size_t)snprintf(why + n, n < len ? len - n : 0, " [%06X]=%02X(want %02X)", a,
                                  ram[a & (RAM_SIZE - 1)], t->fina.ram[5 * i + 4]);
        }
    }
    for (int i = 0; i < written_n; i++) {
        bool listed;
        int want = expected_at(t, written[i], &listed);
        if (!listed && written_v[i] != want) {
            ok = false;
            n += (size_t)snprintf(why + n, n < len ? len - n : 0, " stray write [%06X]=%02X", written[i],
                                  written_v[i]);
        }
    }
    for (uint32_t i = 0; i < t->init.ram_n; i++) {
        ram[le32(t->init.ram + 5 * i) & (RAM_SIZE - 1)] = 0;
    }
    for (uint32_t i = 0; i < t->fina.ram_n; i++) {
        ram[le32(t->fina.ram + 5 * i) & (RAM_SIZE - 1)] = 0;
    }
    for (int i = 0; i < written_n; i++) {
        ram[written[i]] = 0;
    }
    return ok;
}

static void run_file(const char *path)
{
    size_t len;
    uint8_t *buf = load_gz(path, &len);
    if (!buf || len < 8 || memcmp(buf, "MOO ", 4)) {
        fprintf(stderr, "%s: not a MOO file\n", path);
        free(buf);
        return;
    }
    /* The opcode and reg from the file name: "F6.4.MOO.gz" */
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    unsigned op = (unsigned)strtoul(base, NULL, 16);
    int reg = base[2] == '.' && base[3] >= '0' && base[3] <= '7' ? base[3] - '0' + 1 : 0;
    uint16_t mask = masks[op & 0xFF][reg] != 0xFFFF ? masks[op & 0xFF][reg] : masks[op & 0xFF][0];
    uint32_t mask32 = is386 ? csv_mask(base) : 0xFFFFFFFF;
    file_mhave32 = 0;

    long file_total = 0, file_failed = 0, file_skipped = 0;
    file_dsum = file_rsum = 0;
    file_dn = 0;
    const uint8_t *p = buf + 8 + le32(buf + 4);
    const uint8_t *end = buf + len;
    test_t t;
    char why[512];
    while (p + 8 <= end) {
        uint32_t clen = le32(p + 4);
        if (!memcmp(p, "RM32", 4)) {
            state_t top;
            memset(&top, 0, sizeof(top));
            parse_state(p, 8 + clen, &top);
            memcpy(file_m32, top.m32, sizeof(file_m32));
            file_mhave32 = top.mhave32;
        } else if (!memcmp(p, "TEST", 4)) {
            parse_test(p + 8, clen, &t);
            if (is386 && is_revoked(&t)) {
                file_skipped++;
            } else {
                file_total++;
                bool ok = is386 ? run_test386(&t, mask32, why, sizeof(why)) : run_test(&t, mask, why, sizeof(why));
                if (!ok) {
                    file_failed++;
                    if (verbose || file_failed <= show_first) {
                        if (is386) {
                            printf("  %s #%u %s: (eax %08X eflags %08X)%s\n", base, t.idx, t.name,
                                   t.init.r32[E_EAX], t.init.r32[E_EFLAGS], why);
                        } else {
                            printf("  %s #%u %s: (ax %04X flags %04X)%s\n", base, t.idx, t.name,
                                   t.init.regs[R_AX], t.init.regs[R_FLAGS], why);
                        }
                    }
                }
            }
        }
        p += 8 + clen;
    }
    total += file_total;
    failed += file_failed;
    if (file_failed) {
        printf("%-14s %6ld/%ld failed\n", base, file_failed, file_total);
    }
    if (timing && file_dn) {
        double mean = file_dsum / file_dn, dev = 0;
        for (long k = 0; k < file_dn; k++) {
            dev += file_d[k] > mean ? file_d[k] - mean : mean - file_d[k];
        }
        printf("T %-12s %7.2f %6.2f %ld %7.2f\n", base, mean, dev / file_dn, file_dn, file_rsum / file_dn);
    }
    free(buf);
}

int main(int argc, char **argv)
{
    x86_model_t model = X86_8088;
    const char *mask_file = "build/masks_8088.txt";
    int i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-m") && i + 1 < argc) {
            i++;
            model = !strcmp(argv[i], "8086") ? X86_8086 : !strcmp(argv[i], "286") ? X86_80286 :
                    !strcmp(argv[i], "386") ? X86_80386 : !strcmp(argv[i], "386sx") ? X86_80386SX : X86_8088;
            mask_file = model == X86_8086 ? "build/masks_8086.txt" :
                        model == X86_80286 ? "build/masks_80286.txt" : "build/masks_8088.txt";
            halt_after = model == X86_80286;
            is386 = model >= X86_80386;
        } else if (!strcmp(argv[i], "-i")) {
            skip_div_flags = true;
        } else if (!strcmp(argv[i], "-u")) {
            undefined_too = true;
        } else if (!strcmp(argv[i], "-v")) {
            verbose = true;
        } else if (!strcmp(argv[i], "-t")) {
            timing = true;
        } else if (!strcmp(argv[i], "-w")) {
            writable = true;
        } else if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            show_first = atoi(argv[++i]);
        }
    }
    if (is386) {
        load_csv("data/80386/80386.csv");
        load_revoked("data/80386/revocation_list.txt");
    } else {
        load_masks(mask_file);
    }
    ram = aligned_alloc(4096, RAM_SIZE);
    memset(ram, 0, RAM_SIZE);
    for (uint32_t p = 0; p < RAM_SIZE >> 12; p++) {
        page[p] = (uintptr_t)(ram + (p << 12)) | (writable ? 0 : X86_NO_WRITE);
    }
    static const x86_bus_t bus = {
        .read = bus_read, .write = bus_write, .in = io_in, .out = io_out, .inta = inta,
    };
    x86_init(&cpu, model, &bus, page);
    for (; i < argc; i++) {
        run_file(argv[i]);
    }
    printf("%ld tests, %ld failed", total, failed);
    if (time_n) {
        printf(", clocks off by %.2f on average", time_err / time_n);
    }
    printf("\n");
    return failed != 0;
}
