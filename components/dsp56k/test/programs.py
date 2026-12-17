#!/usr/bin/env python3
"""DSP56001 programs with known results (dsp56k.h through build/dsprun).

Each case: assembly (placed at P:$0100, STOP appended), registers and memory
before, expected registers/memory after. Assembled by a56 (build/a56).
Expected values follow Motorola's rules as docs/dsp56001-sketch-2026-12-07.md
states them (sections 3-6), worked out by hand; the manual's own examples are
marked [UM ...]. a56 quirk: an immediate below $100 into X0..Y1/A/B is
encoded in the short form (a fraction in the MS byte): tests use fractions
(#0.5) or values above $FF for those.
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
A56 = os.path.join(HERE, 'build', 'a56')
RUN = os.path.join(HERE, 'build', 'dsprun')

# SR bits
C, V, Z, N, U, E, L = 1, 2, 4, 8, 0x10, 0x20, 0x40
I = 0x300                       # the interrupt mask after reset


def assemble(src):
    with tempfile.TemporaryDirectory() as t:
        path = os.path.join(t, 't.a56')
        with open(path, 'w') as f:
            f.write('\torg\tp:$100\n' + src + '\n\tstop\n\tend\n')
        r = subprocess.run([A56, path], cwd=t, capture_output=True, text=True)
        if 'errors=0' not in r.stdout + r.stderr:
            raise SystemExit('a56 failed:\n' + src + '\n' + r.stdout + r.stderr)
        return open(os.path.join(t, 'a56.out')).read()


def run(src, regs=None, mem=None, dumps=(), extra=()):
    out = assemble(src)
    with tempfile.NamedTemporaryFile('w', suffix='.out', delete=False) as f:
        f.write(out)
        prog = f.name
    args = [RUN, prog]
    for k, v in (regs or {}).items():
        args += ['--set', '%s=%X' % (k, v)]
    for k, v in (mem or {}).items():
        args += ['--mem', '%s=%X' % (k, v)]
    for d in dumps:
        args += ['--dump', d]
    args += list(extra)
    r = subprocess.run(args, capture_output=True, text=True)
    os.unlink(prog)
    return json.loads(r.stdout)


CASES = []


def case(name, src, regs=None, mem=None, expect=None, dumps=(), extra=()):
    CASES.append((name, src, regs, mem, expect or {}, dumps, extra))


# ---- multiply [3.2] ----
case('MPY 0.5 x 0.5 = 0.25', '\tmpy\tx0,y0,a', {'X0': 0x400000, 'Y0': 0x400000},
     expect={'A': 0x00200000000000, 'SR': I | U})
case('MPY -1 x -1 = +1.0 (E set)', '\tmpy\tx0,x0,b', {'X0': 0x800000},
     expect={'B': 0x00800000000000, 'SR': I | E})
case('MOVE B,X0 limits +1.0 to $7FFFFF, L', '\tmpy\tx0,x0,b\n\tmove\tb,x0', {'X0': 0x800000},
     expect={'X0': 0x7FFFFF, 'SR': I | E | L})
case('MOVE B1,X0: the raw bits, no L', '\tmpy\tx0,x0,b\n\tmove\tb1,x0', {'X0': 0x800000},
     expect={'X0': 0x800000, 'SR': I | E})
case('MPY -: negated product', '\tmpy\t-x0,y0,a', {'X0': 0x400000, 'Y0': 0x400000},
     expect={'A': 0xFFE00000000000, 'SR': I | U | N})
case('MPY clears V, keeps C and L', '\tmpy\tx0,y0,a', {'X0': 0x400000, 'Y0': 0x400000, 'SR': I | C | V | L},
     expect={'SR': I | C | L | U})
case('MAC accumulates', '\tmac\tx0,y0,a', {'X0': 0x400000, 'Y0': 0x400000, 'A': 0x00100000000000},
     expect={'A': 0x00300000000000, 'SR': I | U})
case('MACR rounds (tie to even)', '\tmacr\tx0,y0,a', {'X0': 0x000001, 'Y0': 0x400000, 'A': 0x00123455000000},
     expect={'A': 0x00123456000000})
case('MPYR rounds down', '\tmpyr\tx1,y1,b', {'X1': 0x400001, 'Y1': 0x7FFFFF},
     expect={'B': 0x00400000000000})
# (0x400001 * 0x7FFFFF = 0x2000003FFFFF, x2 = 0x4000007FFFFE: A0 below a half)
case('MPYR rounds up', '\tmpyr\tx1,y0,b', {'X1': 0x400001, 'Y0': 0x400001},
     expect={'B': 0x00200001000000})

# ---- rounding [3.4], [UM A.6 RND] ----
case('RND: below half', '\trnd\ta', {'A': 0x00123456789ABC}, expect={'A': 0x00123456000000})
case('RND: tie, even stays', '\trnd\ta', {'A': 0x00123456800000}, expect={'A': 0x00123456000000})
case('RND: tie, odd goes up', '\trnd\ta', {'A': 0x00123455800000}, expect={'A': 0x00123456000000})
case('RND: above half', '\trnd\tb', {'B': 0x00123455800001}, expect={'B': 0x00123456000000})
case('RND: negative tie', '\trnd\ta', {'A': 0xFFFFFFFF800000}, expect={'A': 0x00000000000000})
case('RND scale down: a tie at bit 24, even', '\trnd\ta', {'A': 0x00123455000000, 'SR': I | 0x400},
     expect={'A': 0x00123454000000})
case('RND scale down: above half', '\trnd\ta', {'A': 0x00123455800000, 'SR': I | 0x400},
     expect={'A': 0x00123456000000})
case('RND scale up: at bit 22', '\trnd\ta', {'A': 0x00123456400000, 'SR': I | 0x800},
     expect={'A': 0x00123456000000})

# ---- add, subtract, flags [3.3, 3.6] ----
case('ADD X0,A', '\tadd\tx0,a', {'X0': 0x200000, 'A': 0x00100000000000},
     expect={'A': 0x00300000000000, 'SR': I | U})
case('ADD: carry out of bit 55', '\tadd\tb,a', {'A': 0xFF000000000000, 'B': 0x01000000000000},
     expect={'A': 0, 'SR': I | C | Z | U})
case('ADD: overflow', '\tadd\tb,a', {'A': 0x7F000000000000, 'B': 0x01000000000000},
     expect={'A': 0x80000000000000, 'SR': I | V | L | N | E | U})
case('SUB: borrow', '\tsub\tx0,a', {'X0': 0x000001, 'A': 0},
     expect={'A': 0xFFFFFFFF000000, 'SR': I | C | N | U})
case('ADDL: 2A + B', '\taddl\tb,a', {'A': 0x00100000000000, 'B': 0x00000001000000},
     expect={'A': 0x00200001000000})
case('ADDR: A/2 + B', '\taddr\tb,a', {'A': 0x00200000000002, 'B': 0x00000001000000},
     expect={'A': 0x00100001000001})
case('ADC: + C', '\tadc\tx,a', {'X1': 0x000001, 'X0': 0x000002, 'A': 0, 'SR': I | C},
     expect={'A': 0x00000001000003})
case('SBC: - C', '\tsbc\ty,b', {'Y1': 0, 'Y0': 1, 'B': 0x00000000000003, 'SR': I | C},
     expect={'B': 0x00000000000001})
case('CMP sets flags only', '\tcmp\tx0,a', {'X0': 0x100000, 'A': 0x00100000000000},
     expect={'A': 0x00100000000000, 'SR': I | Z | U})
case('CMPM: |B| - |A|', '\tcmpm\tb,a', {'A': 0xFFF00000000000, 'B': 0x00100000000000},
     expect={'SR': I | Z | U})
case('NEG', '\tneg\ta', {'A': 0x00100000000000}, expect={'A': 0xFFF00000000000, 'SR': I | N | U})
case('ABS', '\tabs\tb', {'B': 0xFFF00000000000}, expect={'B': 0x00100000000000, 'SR': I | U})
case('ABS of the most negative: V', '\tabs\ta', {'A': 0x80000000000000},
     expect={'A': 0x80000000000000, 'SR': I | V | L | N | E | U})
case('TST', '\ttst\ta', {'A': 0x00000000000000, 'SR': I | V | C},
     expect={'SR': I | C | Z | U})
case('CLR', '\tclr\tb', {'B': 0x12345678ABCDEF, 'SR': I | N | V | C | L},
     expect={'B': 0, 'SR': I | C | L | Z | U})
case('E and U: scale up', '\ttst\ta', {'A': 0x00400000000000, 'SR': I | 0x800},
     expect={'SR': I | 0x800 | E})
case('TFR X0,A: sign-extended, A0 0', '\ttfr\tx0,a', {'X0': 0x800000, 'A': 0x00000000123456},
     expect={'A': 0xFF800000000000, 'SR': I})

# ---- shifts and logic ----
case('ASL: C from bit 55, V', '\tasl\ta', {'A': 0x40000000000000},
     expect={'A': 0x80000000000000, 'SR': I | V | L | N | E | U})
case('ASR: C from bit 0', '\tasr\tb', {'B': 0x00000000000003},
     expect={'B': 0x00000000000001, 'SR': I | C | U})
case('LSL on A1 only', '\tlsl\ta', {'A': 0x7F800000123456},
     expect={'A': 0x7F000000123456, 'SR': I | C | Z})
case('LSR: C from bit 24, N 0', '\tlsr\ta', {'A': 0xFF800001000000},
     expect={'A': 0xFF400000000000, 'SR': I | C})
case('ROL: C in', '\trol\tb', {'B': 0x00400000000000, 'SR': I | C},
     expect={'B': 0x00800001000000, 'SR': I | N})
case('ROR: C in at bit 47', '\tror\ta', {'A': 0x00000001000000, 'SR': I | C},
     expect={'A': 0x00800000000000, 'SR': I | C | N})
case('AND X0,A: A2 and A0 kept', '\tand\tx0,a', {'X0': 0x0F0F0F, 'A': 0x12FFFFFF345678},
     expect={'A': 0x120F0F0F345678, 'SR': I})
case('OR, EOR, NOT', '\tor\ty1,a\n\teor\tx1,a\n\tnot\ta', {'Y1': 0x00F000, 'X1': 0x000F00, 'A': 0},
     expect={'A': 0x00FF00FF000000, 'SR': I | N})

# ---- DIV, NORM ----
case('DIV: 0.25 / 0.5 (REP 24)', '\tand\t#$fe,ccr\n\trep\t#24\n\tdiv\tx0,a',
     {'X0': 0x400000, 'A': 0x00200000000000}, expect={'A0': 0x400000})
case('NORM: 1 -> normalized [FM A.7]', '\ttst\ta\n\trep\t#$2f\n\tnorm\tr3,a', {'A': 0x00000000000001, 'R3': 0},
     expect={'A': 0x00400000000000, 'R3': 0xFFD2})

# ---- moves [4.2] ----
case('XY move with MAC (move then operate)', '\tmac\tx0,y0,a\tx:(r0)+,x0\ty:(r4)+,y0',
     {'X0': 0x400000, 'Y0': 0x400000, 'A': 0, 'R0': 0x10, 'R4': 0x20},
     {'X:10': 0x200000, 'Y:20': 0x100000},
     expect={'A': 0x00200000000000, 'X0': 0x200000, 'Y0': 0x100000, 'R0': 0x11, 'R4': 0x21})
case('accumulator as move source: the old value', '\tadd\tx0,a\ta,x1',
     {'X0': 0x100000, 'A': 0x00200000000000}, expect={'A': 0x00300000000000, 'X1': 0x200000})
case('L: move A to memory, back as AB', '\tmove\ta,l:$40\n\tmove\tl:$40,b',
     {'A': 0x00123456789ABC}, expect={'B': 0x00123456789ABC}, dumps=['X:40:1', 'Y:40:1'])
case('L:AB writes A and B', '\tmove\tl:$40,ab', {}, {'X:40': 0x123456, 'Y:40': 0x800000},
     expect={'A': 0x00123456000000, 'B': 0xFF800000000000})
case('I: short immediate: fraction / integer', '\tmove\t#0.5,x0\n\tmove\t#$12,r1\n\tmove\t#$34,a0',
     {'A': 0}, expect={'X0': 0x400000, 'R1': 0x12, 'A': 0x00000000000034})
case('X:R class I', '\tmove\tx:(r1)+,x0\ta,y1', {'A': 0x00111111000000, 'R1': 0x30}, {'X:30': 0x222222},
     expect={'X0': 0x222222, 'Y1': 0x111111, 'R1': 0x31})
case('R:Y class I', '\tmove\tb,x1\ty:(r5)-,y0', {'B': 0x00333333000000, 'R5': 0x30}, {'Y:30': 0x444444},
     expect={'X1': 0x333333, 'Y0': 0x444444, 'R5': 0x2F})
case('class II: A,X:ea X0,A', '\tmove\ta,x:(r2)\tx0,a', {'A': 0x00555555000000, 'X0': 0x666666, 'R2': 0x50},
     expect={'A': 0x00666666000000}, dumps=['X:50:1'])
case('U: AGU update', '\tmove\t(r3)+n3', {'R3': 0x10, 'N3': 5}, expect={'R3': 0x15})

# ---- AGU [2.2] ----
case('modulo 5: (R0)+ wraps', '\tdo\t#7,lend\n\tmove\t(r0)+\nlend', {'R0': 0x20, 'M0': 4}, expect={'R0': 0x22})
case('modulo 5: five steps come back to the base', '\tdo\t#5,lend\n\tmove\t(r0)+\nlend', {'R0': 0x20, 'M0': 4},
     expect={'R0': 0x20})
case('modulo 5: (R0)- wraps', '\tmove\t(r0)-', {'R0': 0x20, 'M0': 4}, expect={'R0': 0x24})
case('modulo 21: +N', '\tmove\t(r1)+n1', {'R1': 0x52, 'M1': 20, 'N1': 10}, expect={'R1': 0x47})
case('reverse carry: 8 points', '\tdo\t#3,lend\n\tmove\t(r0)+n0\nlend', {'R0': 0, 'M0': 0, 'N0': 4},
     expect={'R0': 6})
case('(Rn+Nn): Rn unchanged', '\tmove\tx:(r2+n2),x0', {'R2': 0x10, 'N2': 3}, {'X:13': 0x777777},
     expect={'X0': 0x777777, 'R2': 0x10})
case('-(Rn): predecrement', '\tmove\tx:-(r2),x0', {'R2': 0x10}, {'X:F': 0x777777},
     expect={'X0': 0x777777, 'R2': 0xF})

# ---- loops [4.4] ----
case('DO #5: five passes', '\tdo\t#5,lend\n\tadd\tx0,a\nlend', {'X0': 0x010000, 'A': 0},
     expect={'A': 0x00050000000000, 'SR': I | U, 'SP': 0, 'LC': 0})
case('DO restores LA, LC', '\tdo\t#2,lend\n\tnop\nlend', {'LA': 0x1234, 'LC': 0x55},
     expect={'LA': 0x1234, 'LC': 0x55, 'SP': 0})
case('nested DO', '\tdo\t#3,o\n\tdo\t#4,i\n\tadd\tx0,a\ni\n\tnop\no', {'X0': 0x010000, 'A': 0},
     expect={'A': 0x000C0000000000, 'SP': 0})
case('ENDDO leaves early', '\tdo\t#10,lend\n\tadd\tx0,a\n\tenddo\n\tnop\nlend', {'X0': 0x010000, 'A': 0},
     expect={'A': 0x00010000000000, 'SP': 0})
case('REP #4', '\trep\t#4\n\tadd\tx0,a', {'X0': 0x010000, 'A': 0, 'LC': 0x77},
     expect={'A': 0x00040000000000, 'LC': 0x77})
# counts whose low byte has bits 7-6 = 10 (#$80-$BF, + $100 steps) once read as the register forms' invalid
# 10 (2026-12-07: the PROM's DO #189 copy loop taken as illegal); every count's byte pattern
for n in (0x80, 0xBD, 0xC0, 0x1BF, 0x2FF, 0xFFF):
    case('DO #$%X: count bits 15-8 %02X' % (n, n & 0xFF), '\tdo\t#$%x,lend\n\tadd\tx0,a\nlend' % n,
         {'X0': 0x000001, 'A': 0}, expect={'A': n << 24, 'SP': 0, 'LC': 0})
    case('REP #$%X' % n, '\trep\t#$%x\n\tadd\tx0,a' % n, {'X0': 0x000001, 'A': 0}, expect={'A': n << 24})
case('REP X0 (register count)', '\trep\tx0\n\tasl\ta', {'X0': 3, 'A': 1}, expect={'A': 8})

# ---- program control ----
case('JSR / RTS', '\tjsr\tfn1\n\tadd\tx0,a\n\tjmp\tdone\nfn1\n\tadd\tx0,a\n\trts\ndone',
     {'X0': 0x010000, 'A': 0}, expect={'A': 0x00020000000000, 'SP': 0})
case('Jcc taken / not', '\ttst\ta\n\tjeq\tyes\n\tmove\t#$123,r0\nyes\n\tjne\tno\n\tmove\t#$456,r1\nno',
     {'A': 0}, expect={'R0': 0, 'R1': 0x456})
case('JCLR on a register bit', '\tjclr\t#3,x0,skip\n\tmove\t#$111,r0\nskip', {'X0': 0x8}, expect={'R0': 0x111})
case('JSET on memory', '\tjset\t#23,x:$20,skip\n\tmove\t#$111,r0\nskip', {}, {'X:20': 0x800000},
     expect={'R0': 0})
case('BSET/BCLR/BCHG/BTST', '\tbset\t#0,x:$20\n\tbclr\t#23,x:$20\n\tbchg\t#4,x:$20\n\tbtst\t#4,x:$20', {},
     {'X:20': 0x800000}, expect={'SR': I | C, 'X:0020': 0x11}, dumps=['X:20:1'])
case('Tcc: transfer if', '\ttst\ta\n\ttne\tx0,b\n\tteq\tx1,a\tr0,r1', {'A': 0, 'X0': 0x111111, 'X1': 0x222222,
     'R0': 0x42}, expect={'A': 0x00222222000000, 'B': 0, 'R1': 0x42})
case('LUA', '\tlua\t(r0)+n0,r1\n\tlua\t(r2)-,n3', {'R0': 0x10, 'N0': 4, 'R2': 0x20},
     expect={'R0': 0x10, 'R1': 0x14, 'R2': 0x20, 'N3': 0x1F})
case('MOVEC, ANDI, ORI', '\tmovec\t#$12,m0\n\tori\t#$4,ccr\n\tandi\t#$fe,mr', {'SR': I},
     expect={'M0': 0x12, 'SR': 0x0200 | Z})
case('MOVEM to and from P:', '\tmovem\tx0,p:$300\n\tmovem\tp:$300,y1', {'X0': 0xABCDEF},
     expect={'Y1': 0xABCDEF})
case('SSH push and pop', '\tmovec\tx0,ssh\n\tmovec\tssh,y0', {'X0': 0x1234}, expect={'Y0': 0x1234, 'SP': 0})

# ---- the data ROMs, the bootstrap ROM ----
case('X ROM: mu-law (DE)', '\tori\t#4,omr\n\tnop\n\tmove\tx:$100,x0\n\tmove\tx:$17f,x1',
     expect={'X0': 0x7D7C00, 'X1': 0})
case('Y ROM: sine', '\tori\t#4,omr\n\tnop\n\tmove\ty:$140,x0\n\tmove\ty:$1c0,x1', expect={'X0': 0x7FFFFF, 'X1': 0x800000})
case('OMR: the data map at once (SIM56000; the Falcon\'s Sexy Eyes reads the ROM right after)',
     '\tori\t#4,omr\n\tmove\tx:$100,x0', {}, {'X:100': 0x111111}, expect={'X0': 0x7D7C00})


# ---- the AGU's modulo arithmetic against SIM56000 (diff_sim.py, 2026-12-07): Nn signed, the wrap
# decided by the k low bits, Mn $8000-$FFFE (reserved) as plain modulo ----
case('modulo 8: (R5)+N5 with N5 = -2 steps back', '\tmove\t(r5)+n5', {'R5': 0x2A, 'M5': 7, 'N5': 0xFFFE},
     expect={'R5': 0x28})
case('modulo 8: (R6)-N6 with N6 = -2 steps forward', '\tmove\t(r6)-n6', {'R6': 0x2A, 'M6': 7, 'N6': 0xFFFE},
     expect={'R6': 0x2C})
case('modulo 8: LUA (R1)+N1, N1 = -3, wraps', '\tlua\t(r1)+n1,r2', {'R1': 0x41, 'M1': 7, 'N1': 0xFFFD},
     expect={'R1': 0x41, 'R2': 0x46})
case('modulo 38: R0 above the buffer, (R0)- just decrements', '\tmove\t(r0)-', {'R0': 0x132D, 'M0': 0x25},
     expect={'R0': 0x132C})
case('modulo 6: R0=6 M0=5 N0=0, (R0)+N0 -> 0 [FM 4.4.2.2]', '\tmove\t(r0)+n0', {'R0': 6, 'M0': 5, 'N0': 0},
     expect={'R0': 0})
case('modulo 8: N = 8 = 2^k jumps to the next block [FM 4.4.2.2]', '\tmove\t(r3)+n3',
     {'R3': 0x4387, 'M3': 7, 'N3': 8}, expect={'R3': 0x438F})
case('reserved M $AE3F: modulo $AE40 (SIM56000)', '\tmove\t(r4)+', {'R4': 0xF65E, 'M4': 0xAE3F},
     expect={'R4': 0x481F})

# ---- found by diff_sim.py against Motorola's SIM56000 (2026-12-07) ----
case('JSET leaves C alone [FM Table A-5]', '\tjset\t#0,x0,k1\n\tnop\nk1', {'X0': 1, 'SR': I}, expect={'SR': I})
case('JSCLR leaves C alone', '\tjsclr\t#0,x1,fn1\n\tjmp\tk1\nfn1\n\trts\nk1', {'X1': 0, 'SR': I | C},
     expect={'SR': I | C, 'SP': 0})
case('JCLR on A: L if limited, C alone', '\tjclr\t#0,a,k1\n\tnop\nk1', {'A': 0x01000000000000, 'SR': I},
     expect={'SR': I | L})
case('DO: a two-word last instruction (LA its second word)', '\tdo\t#3,lend\n\tadd\tx1,a\n\tmove\ta,x:$1234\nlend',
     {'X1': 0x000100, 'A': 0}, expect={'A': 0x00000300000000, 'SP': 0, 'SR': I | U}, dumps=['X:1234:1'])
case('DO: MOVEM P:$300 (two words) last', '\tdo\t#3,lend\n\tadd\tx1,a\n\tmovem\ta1,p:$300\nlend',
     {'X1': 0x000100, 'A': 0}, expect={'A': 0x00000300000000, 'SP': 0})
case('MOVE R0,X:(R0)+ stores the old R0, MOVE R1,X:-(R1) the new R1', '\tmove\tr0,x:(r0)+\n\tmove\tr1,x:-(r1)\n'
     '\tmovem\tr2,p:(r2)+\n\tmove\tn3,y:(r3)+n3', {'R0': 0x20, 'R1': 0x30, 'R2': 0x340, 'R3': 0x40, 'N3': 5},
     dumps=['X:20:1', 'X:2F:1', 'P:340:1', 'Y:40:1'],
     expect={'X:0020': 0x20, 'X:002F': 0x2F, 'P:0340': 0x340, 'Y:0040': 5, 'R0': 0x21, 'R1': 0x2F, 'R2': 0x341,
             'R3': 0x45})
case('NORM without a shift: E U N Z from D, V cleared', '\tnorm\tr0,a', {'A': 0x00400000000000, 'SR': I | V | Z | C},
     expect={'SR': I | C, 'R0': 0, 'A': 0x00400000000000})
case('stack location 0 is not implemented: SSL at SP 0 reads 0 [UM 6.4.7.1]', '\tmovec\tx0,ssl\n\tmovec\tssl,y0',
     {'X0': 0x1234, 'SP': 0}, expect={'Y0': 0, 'SP': 0})
case('CMPM: |-1.0 (56 bits)| - |B| does not overflow', '\tcmpm\tb,a', {'A': 0x80000000000000, 'B': 0x00000001000000,
     'SR': I}, expect={'SR': I | E | U})
case('CMPM: |-1.0 (56 bits)| - 0 overflows', '\tcmpm\tb,a', {'A': 0x80000000000000, 'B': 0, 'SR': I},
     expect={'SR': I | V | L | N | E | U})
# reserved encodings (SIM56000 refuses them; the manual's tables don't have them): the illegal-instruction trap
case('class II move with an absolute address: reserved, illegal [FM A.7 X:R class II]', '\tdc\t$0830A2', {'A': 0},
     expect={'ILLEGAL': 1, 'A': 0})
case('ea 110010 (neither absolute nor immediate): reserved, illegal [FM Table A-3]', '\tdc\t$56F2A0', {'A': 0},
     expect={'ILLEGAL': 1, 'A': 0})
case('MOVEC #xx with bits 7-5 111 (not 101): reserved, illegal, OMR untouched', '\tdc\t$05E3FA', {'A': 0},
     expect={'ILLEGAL': 1, 'OMR': 0})
case('RESET (the instruction) leaves the BCR [UM Table 8-11]', '\tmovep\t#$1234,x:$fffe\n\treset\n'
     '\tmovep\tx:$fffe,x0', {}, expect={'X0': 0x1234})
# clocks (CLK: the run's, the STOP's 2 included) [UM Tables A-6 to A-14]
case('MOVEP X0,X:<<$FFFE: 4 clocks, a data ALU register too [UM A-9]', '\tmovep\tx0,x:$fffe', {'X0': 0},
     expect={'CLK': 6})
case('XY move, both external: 2 more clocks [UM A-14]', '\tmove\tx:(r0),x0\ty:(r4),y0', {'R0': 0x1000, 'R4': 0x1000},
     expect={'CLK': 6})
case('L: move, both external: 2 more clocks [UM A-14]', '\tmove\tl:$1000,a', {}, expect={'CLK': 8})
case('Y:$FFC0 (I/O): the BCR\'s I/O wait states [UM A-14]', '\tmove\ty:$ffc0,x0', {}, expect={'CLK': 7},
     extra=('--bcr', '0001'))


# ---- the 16 conditions [3.6], against this independent table, over random CCRs ----
CC_NAMES = ['cc', 'ge', 'ne', 'pl', 'nn', 'ec', 'lc', 'gt', 'cs', 'lt', 'eq', 'mi', 'nr', 'es', 'ls', 'le']


def cc_true(i, sr):
    c, v, z, n, u, e, l = (bool(sr & b) for b in (C, V, Z, N, U, E, L))
    base = [not c, not (n ^ v), not z, not n, not (z or (not u and not e)), not e, not l,
            not (z or (n ^ v))][i & 7]
    return (not base) if i & 8 else base


def cond_cases():
    import random
    rng = random.Random(56)
    src = ''
    for i, cc in enumerate(CC_NAMES):              # (an untaken jump marks R0-R7, N0-N7: moves keep the CCR)
        src += '\tj%s\tk%d\n\tmove\t#1,%s%d\nk%d\n' % (cc, i, 'r' if i < 8 else 'n', i & 7, i)
    for k in range(32):
        sr = I | rng.getrandbits(7)
        expect = {('R%d' if i < 8 else 'N%d') % (i & 7): 0 if cc_true(i, sr) else 1 for i in range(16)}
        expect['SR'] = sr
        case('conditions, CCR %02X' % (sr & 0xFF), src, {'SR': sr}, expect=expect)


cond_cases()


def main():
    bad = 0
    for name, src, regs, mem, expect, dumps, extra in CASES:
        r = run(src, regs, mem, dumps, extra)
        errs = []
        if r.get('illegal') and 'ILLEGAL' not in expect:
            errs.append('illegal instruction')
        for k, v in expect.items():
            if k == 'A0':
                got = int(r['A'], 16) & 0xFFFFFF
            elif k == 'CLK':
                got = r['clk']
            elif k == 'ILLEGAL':
                got = r['illegal']
            else:
                got = int(r[k], 16)
            if got != v:
                errs.append('%s %X (want %X)' % (k, got, v))
        if errs:
            bad += 1
            print('FAIL %s: %s' % (name, ', '.join(errs)))
    print('programs: %d cases, %d failed' % (len(CASES), bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
