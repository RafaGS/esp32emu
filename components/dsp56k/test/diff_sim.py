#!/usr/bin/env python3
"""The DSP56001 core (build/dsprun) against Motorola's own simulator.

Random straight-line programs (the data ALU with every parallel move form,
bit operations, every AGU mode with linear, modulo and reverse-carry
modifiers, DO/REP/ENDDO, Jcc/JScc/JSR/RTS/RTI, J*bit, Tcc, NORM, DIV, the
scaling modes, MOVEC/MOVEM/MOVEP, ANDI/ORI) from random registers, stack
and memory, assembled by Motorola's ASM56000 and run by its SIM56000 (the
oracle: sim56.py, which drives both under DOSBox), then the same binary
run by dsprun. Compared: every register, SR bit by bit, the 15 stack
levels, LA/LC, the memory windows the programs use (and anything dsprun
wrote outside them), and the clock count (a separate list).

  diff_sim.py [-n CASES] [--seed S] [-j JOBS] [--oracle PATH] [--class C,...]
              [--length N] [--minimize N] [--out FILE] [--strict-clock] [--quiet]
  diff_sim.py --replay FILE [--index I] [--trace]   run saved cases again
  make diff [N=2000] [SEED=1]

The oracle: --oracle (sim56.py or its folder), else $SIM56_ORACLE. Without
it (or without its DOSBox and Motorola's tools) the script says so and
exits 0: neither is in the repository.

Classes (--class): alu, moves, agu, flow, bits, ctrl, divnorm, scale, mix
(4-13 items each); timing and waits (1-3 items, so a clock difference names
its instruction; waits with random BCR wait states); extp (the program in
external P: memory, random BCR); decode (random instruction words, reserved
ones too: SIM56000 halts at words it refuses, and so does dsprun
--stop-illegal before comparing).

Differences are sorted into: state (registers, flags, stack, memory: a bug
in one of the two), pipeline (the assembler flagged a pipeline hazard: the
simulator models the 3-stage pipeline, the core doesn't), and clocks; each
group either matches an entry of KNOWN below (printed with its
explanation) or is UNEXPLAINED (examples shrunk line by line). Exit status
1 if any state difference is unexplained (--strict-clock: or a clock one).
"""
import argparse
import collections
import concurrent.futures
import importlib.util
import json
import os
import random
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
RUN = os.path.join(HERE, 'build', 'dsprun')

ORG = 0x100
STOP = 0x000087
# memory the programs use: X/Y $0000-$01FF (internal and external), P $0000-$00FF (MOVEM/MOVEP data),
# Y:$FFC0-$FFFF (external I/O, MOVEP); X/Y $0000-$0007 hold loop counts (never written)
WINDOWS = [('x', 0, 0x200), ('y', 0, 0x200), ('p', 0, 0x100), ('y', 0xFFC0, 64)]
COUNT_CELLS = 8
OSC_FILL = 4                    # the simulator's clocks of pipeline fill before the first instruction
STOP_CLOCKS = 2                 # dsprun counts the STOP that ends its run

ACC = ('a', 'b')
DATA = ('x0', 'x1', 'y0', 'y1')
QQQ = (('x0', 'x0'), ('y0', 'y0'), ('x1', 'x0'), ('y1', 'y0'), ('x0', 'y1'), ('y0', 'x0'), ('x1', 'y0'), ('y1', 'x1'))
CCS = ('cc', 'ge', 'ne', 'pl', 'nn', 'ec', 'lc', 'gt', 'cs', 'lt', 'eq', 'mi', 'nr', 'es', 'ls', 'le')
MOVE_REGS = DATA + ('a0', 'a1', 'a2', 'b0', 'b1', 'b2', 'a', 'b') + \
    tuple('r%d' % i for i in range(8)) + tuple('n%d' % i for i in range(8))
CTRL = ('sr', 'omr', 'sp', 'ssh', 'ssl', 'la', 'lc')
ALL_REGS = MOVE_REGS + tuple('m%d' % i for i in range(8)) + CTRL


def other(acc):
    return 'b' if acc == 'a' else 'a'


def family(reg):
    """The register a move writes, as the assembler's duplicate-destination rule sees it"""
    if reg[0] in 'ab' and reg not in ('ab', 'ba'):
        return {reg[0]}
    if reg in ('ab', 'ba'):
        return {'a', 'b'}
    if reg == 'x':
        return {'x0', 'x1'}
    if reg == 'y':
        return {'y0', 'y1'}
    return {reg}


def rev16(v):
    return int('{:016b}'.format(v & 0xFFFF)[::-1], 2)


def s16(v):
    v &= 0xFFFF
    return v - 0x10000 if v & 0x8000 else v


def agu_add(r, off, m, minus=None):
    """The AGU's update (SIM56000's, see dsp56k.c's agu_update): r by off (+-1, +-Nn as signed)"""
    if minus is None:
        minus = off < 0
    v = (-off if minus else off) & 0xFFFF
    if m == 0xFFFF:
        return (r + off) & 0xFFFF
    if m == 0:
        return rev16(rev16(r) - rev16(v)) if minus else rev16(rev16(r) + rev16(v))
    size = 1 << m.bit_length()
    mask = size - 1
    low = (r & mask) + (((~v & mask) + 1) if minus else (v & mask))
    dec = s16(v) >= 0 if minus else s16(v) < 0
    t = r + (-v if minus else v)
    if not dec and low > m:
        t -= m + 1
    elif dec and low < size:
        t += m + 1
    return t & 0xFFFF


class Unknown(Exception):
    pass


class Agu:
    """What the generator knows of R, N, M (None: data-dependent)"""

    def __init__(self, r, n, m):
        self.r, self.n, self.m = list(r), list(n), list(m)

    def copy(self):
        return Agu(self.r, self.n, self.m)

    def merge(self, other):
        for k in ('r', 'n', 'm'):
            a, b = getattr(self, k), getattr(other, k)
            for i in range(8):
                if a[i] != b[i]:
                    a[i] = None


def in_window(space, addr, write):
    if space in 'xy':
        if 0xFFC0 <= addr <= 0xFFFF and space == 'y':
            return True
        return COUNT_CELLS <= addr < 0x200 if write else 0 <= addr < 0x200
    if space == 'p':
        return 0 <= addr < 0x100
    return False


class Ins:
    """An instruction (or label) of a generated program"""
    __slots__ = ('text', 'fx', 'aguw', 'aguu', 'ctrlw', 'ctrlr', 'kind', 'words', 'reads_ssh')

    def __init__(self, text, fx=None, aguw=(), aguu=(), ctrlw=(), ctrlr=(), kind='op', words=1, reads_ssh=False):
        self.text, self.fx, self.kind, self.words = text, fx, kind, words
        self.aguw, self.aguu = set(aguw), set(aguu)
        self.ctrlw, self.ctrlr = set(ctrlw), set(ctrlr)
        self.reads_ssh = reads_ssh


class Reject(Exception):
    pass


class Gen:
    """One random program and its starting state"""

    CLASSES = {
        # class: weights of the instruction families
        'alu': dict(alu=10, agu=1, bit=1, tcc=1, lua=0.3, ccr=0.5),
        'moves': dict(alu=6, agu=3, bit=1, movec=1, movem=1, movep=1, lua=1),
        'agu': dict(alu=3, agu=6, lua=2, movec=1.5, rep=1, do=1),
        'flow': dict(alu=4, agu=1, do=2, rep=2, jcc=2, jsr=1.5, jbit=1.5, tcc=1, enddo=1, jmpr=0.5),
        'bits': dict(alu=3, bit=6, jbit=3, ccr=1),
        'ctrl': dict(alu=3, movec=4, movem=2, movep=2, ccr=2, mr=1.5, omr=1, stack=2, bit=1),
        'divnorm': dict(alu=3, div=4, norm=3, rep=1, tcc=1),
        'scale': dict(alu=8, mr=2, agu=1, rnd=2),
        'mix': dict(alu=6, agu=2, bit=1.5, jbit=1, tcc=1, lua=0.5, movec=1, movem=0.7, movep=0.7, ccr=0.7,
                    mr=0.5, omr=0.3, stack=0.5, div=1, norm=1, rep=1, do=1, jcc=1, jsr=0.7, enddo=0.4, jmpr=0.3),
    }
    # 1-3 items (a clock difference then names its instruction); 'waits': the BCR's wait states too
    CLASSES['timing'] = dict(CLASSES['mix'])
    CLASSES['waits'] = dict(CLASSES['mix'])
    SHORT = ('timing', 'waits')
    # the program in external P: memory with wait states (fetches, jumps' refills)
    CLASSES['extp'] = dict(CLASSES['mix'])
    # random instruction words (every encoding, reserved ones too): make_decode_case()
    CLASSES['decode'] = dict(alu=1)

    def __init__(self, rng, cls):
        self.rng = rng
        self.cls = cls
        self.weights = self.CLASSES[cls]
        self.labels = 0
        self.subs = []
        self.init_state()

    # ---- starting state ----
    def rand24(self):
        rng = self.rng
        k = rng.random()
        if k < 0.15:
            return rng.choice([0, 0x800000, 0x7FFFFF, 0x400000, 0xC00000, 1, 0xFFFFFF, 0x000100])
        if k < 0.3:
            return rng.getrandbits(12)
        return rng.getrandbits(24)

    def rand56(self):
        rng = self.rng
        k = rng.random()
        if k < 0.1:
            return rng.choice([0, 0x80000000000000, 0x7FFFFFFFFFFFFF, 0x00800000000000, 0xFF800000000000,
                               0x007FFFFF000000, 0xFF7FFFFFFFFFFF, 0x00000000800000, 0x00000001800000,
                               0x00400000000000, 0xFFC00000000000, 0x00000000000001])
        if k < 0.6:                                     # a value in A1:A0, A2 its sign
            v = rng.getrandbits(48)
            return v | (0xFF << 48 if v >> 47 else 0)
        if k < 0.75:
            return rng.getrandbits(32)
        return rng.getrandbits(56)

    def init_state(self):
        rng = self.rng
        regs = {'a': self.rand56(), 'b': self.rand56()}
        for r in DATA:
            regs[r] = self.rand24()
        r, n, m = [], [], []
        for i in range(8):
            k = rng.random()
            if k < 0.45:
                mv = 0xFFFF
            elif k < 0.6:
                mv = 0
            else:
                mv = rng.choice([1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 20, 31, 32, 47, 63, rng.randrange(1, 0x100)])
            rv = rng.randrange(0x20, 0x1E0)
            if mv == 0:
                nv = rng.choice([1, 2, 4, 8, 16, 32, 64, 128, rng.randrange(0, 0x40)])
                rv = rng.randrange(0, 0x100)
            elif mv == 0xFFFF:
                nv = rng.choice([0, 1, 2, 3, 5, 8, 16, rng.randrange(0, 0x20), -rng.randrange(1, 0x20)])
            else:
                M = mv + 1
                size = 1 << mv.bit_length()
                k2 = rng.random()
                if k2 < 0.7:
                    nv = rng.randrange(-M, M + 1)
                elif k2 < 0.85:
                    nv = size * rng.choice([1, -1])
                else:
                    nv = rng.randrange(-M, M + 1)
                if size >= 0x100:
                    rv = rng.randrange(0x20, 0x100)
            r.append(rv & 0xFFFF)
            n.append(nv & 0xFFFF)
            m.append(mv)
        self.agu = Agu(r, n, m)
        for i in range(8):
            regs['r%d' % i], regs['n%d' % i], regs['m%d' % i] = r[i], n[i], m[i]
        scale = rng.choice([0, 0, 0, 1, 2])
        regs['sr'] = 0x0300 | (scale << 10) | rng.getrandbits(7)
        self.omr = rng.choice([0, 2, 2])
        if self.cls in ('ctrl', 'mix') and rng.random() < 0.15:
            self.omr |= 0x04                            # the data ROMs
        regs['omr'] = self.omr
        self.sp = rng.choice([0, 0, 1, 2, 3, 5])
        regs['sp'] = self.sp
        regs['la'] = rng.getrandbits(16)
        regs['lc'] = rng.getrandbits(16)
        self.regs = regs
        self.stack = [[rng.getrandbits(16), rng.getrandbits(16)] for _ in range(15)]
        # memory: count cells (loop counts 1-4 in the low 16 bits), random data
        self.mem = {}
        for sp in 'xy':
            words = []
            for a in range(0x200):
                if a < COUNT_CELLS:
                    words.append((rng.getrandbits(8) << 16) | rng.randrange(1, 5))
                else:
                    words.append(self.rand24())
            self.mem[sp] = words
        self.mem['p'] = [self.rand24() for _ in range(0x100)]
        self.mem['io'] = [self.rand24() for _ in range(64)]

    # ---- effective addresses ----
    def known(self, i, need_n):
        a = self.agu
        return a.r[i] is not None and a.m[i] is not None and (not need_n or a.n[i] is not None)

    def rn_access(self, space, write, i, mode):
        """The closure for an Rn-based access: updates the state, returns the accesses"""
        def fx(st, space=space, write=write, i=i, mode=mode):
            r, n, m = st.r[i], st.n[i], st.m[i]
            if r is None or m is None or (mode in ('+n', '-n', 'rn') and n is None):
                raise Unknown()
            if mode == '()':
                return [(space, r, write)]
            if mode == 'rn':
                return [(space, agu_add(r, s16(n), m, False), write)]
            if mode == '-(':
                r = agu_add(r, -1, m, True)
                st.r[i] = r
                return [(space, r, write)]
            off = s16(n) if mode == '+n' else -s16(n) if mode == '-n' else 1 if mode == '+' else -1
            st.r[i] = agu_add(r, off, m, mode in ('-n', '-'))
            return [(space, r, write)]
        return fx

    MODE_TEXT = {'()': '(r%d)', '+n': '(r%d)+n%d', '-n': '(r%d)-n%d', '+': '(r%d)+', '-': '(r%d)-',
                 'rn': '(r%d+n%d)', '-(': '-(r%d)'}
    UPDATING = ('+n', '-n', '+', '-', '-(')

    def try_fx(self, fx, accesses_ok=in_window):
        st = self.agu.copy()
        try:
            acc = fx(st)
        except Unknown:
            return False
        return all(accesses_ok(s, a, w) for s, a, w in acc)

    def ea(self, space, write, modes=None, imm=False, absolute=True, regs=range(8), update=True, avoid=()):
        """An effective address: (text, fx, words, rn used or None, imm value or None)"""
        rng = self.rng
        modes = list(modes or ('()', '+n', '-n', '+', '-', 'rn', '-('))
        if not update:
            modes = [m for m in modes if m not in self.UPDATING]
        for _ in range(12):
            k = rng.random()
            if imm and not write and k < 0.12:
                v = self.rand24()
                return '#$%06X' % v if rng.random() < 0.8 else '#>$%X' % v, None, 2, None, v
            if absolute and k < 0.3:
                if space == 'p':
                    addr = rng.randrange(0, 0x100)
                else:
                    addr = rng.randrange(COUNT_CELLS if write else 0, 0x200)
                    if addr < 0x40 and rng.random() < 0.6:
                        pass
                pre = rng.choice(['', '', '>']) if addr < 0x40 else ''
                fx = (lambda st, s=space, a=addr, w=write: [(s, a, w)])
                return '%s:%s$%X' % (space, pre, addr), fx, (2 if addr >= 0x40 or pre == '>' else 1), None, None
            mode = rng.choice(modes)
            cand = [i for i in regs if i not in avoid and self.known(i, mode in ('+n', '-n', 'rn'))]
            if not cand:
                continue
            i = rng.choice(cand)
            fx = self.rn_access(space, write, i, mode)
            if not self.try_fx(fx):
                continue
            t = self.MODE_TEXT[mode]
            t = t % ((i, i) if t.count('%') == 2 else (i,))
            return '%s:%s' % (space, t), fx, 1, i, None
        raise Reject()

    def xy_ea(self, space, write, bank, avoid=()):
        rng = self.rng
        regs = range(0, 4) if bank == 0 else range(4, 8)
        for _ in range(10):
            mode = rng.choice(['()', '+n', '-', '+'])
            cand = [i for i in regs if i not in avoid and self.known(i, mode == '+n')]
            if not cand:
                raise Reject()
            i = rng.choice(cand)
            fx = self.rn_access(space, write, i, mode)
            if self.try_fx(fx):
                t = self.MODE_TEXT[mode]
                return '%s:%s' % (space, t % ((i, i) if t.count('%') == 2 else (i,))), fx, i
        raise Reject()

    # ---- parallel moves and the data ALU ----
    def alu(self, dest=None):
        """(text, accumulator written or None, rnd/scale-sensitive)"""
        rng = self.rng
        D = dest or rng.choice(ACC)
        S = other(D)
        k = rng.random()
        ops = [('mpy', 3), ('mpyr', 2), ('mac', 3), ('macr', 2), ('add', 3), ('sub', 3), ('adc', 1), ('sbc', 1),
               ('addl', 1), ('addr', 1), ('subl', 1), ('subr', 1), ('cmp', 2), ('cmpm', 1), ('tfr', 2), ('and', 1),
               ('or', 1), ('eor', 1), ('tst', 1), ('clr', 1), ('rnd', 1), ('neg', 1), ('abs', 1), ('asl', 1),
               ('asr', 1), ('lsl', 1), ('lsr', 1), ('rol', 1), ('ror', 1), ('not', 1), ('move', 3)]
        tot = sum(w for _, w in ops)
        x = k * tot
        for op, w in ops:
            x -= w
            if x < 0:
                break
        if op in ('mpy', 'mpyr', 'mac', 'macr'):
            s1, s2 = rng.choice(QQQ)
            if rng.random() < 0.3:
                s1, s2 = s2, s1
            return '%s %s%s,%s,%s' % (op, rng.choice(['', '', '-', '+']), s1, s2, D), D
        if op in ('add', 'sub'):
            return '%s %s,%s' % (op, rng.choice([S, 'x', 'y', 'x0', 'y0', 'x1', 'y1']), D), D
        if op in ('adc', 'sbc'):
            return '%s %s,%s' % (op, rng.choice(['x', 'y']), D), D
        if op in ('addl', 'addr', 'subl', 'subr'):
            return '%s %s,%s' % (op, S, D), D
        if op in ('cmp', 'cmpm'):
            return '%s %s,%s' % (op, rng.choice([S, 'x0', 'y0', 'x1', 'y1']), D), None
        if op == 'tfr':
            return 'tfr %s,%s' % (rng.choice([S, 'x0', 'y0', 'x1', 'y1']), D), D
        if op in ('and', 'or', 'eor'):
            return '%s %s,%s' % (op, rng.choice(DATA), D), D
        if op == 'tst':
            return 'tst %s' % D, None
        if op == 'move':
            return 'move', None
        return '%s %s' % (op, D), D

    def pmove(self, alu_dest, in_sub=False, update=True, avoid=()):
        """A parallel move: (text, fx list, AGU regs written {name: value or None}, AGU regs used, words,
        registers written)"""
        rng = self.rng
        busy = family(alu_dest) if alu_dest else set()
        forms = [('none', 3), ('imm', 2), ('reg', 2), ('upd', 1), ('x', 4), ('y', 4), ('l', 2), ('xr', 2), ('ry', 2),
                 ('xy', 4), ('c2', 1)]
        if in_sub:
            forms = [f for f in forms if f[0] in ('none', 'imm', 'reg', 'x', 'y', 'l', 'xr', 'ry')]
        tot = sum(w for _, w in forms)
        x = rng.random() * tot
        for form, w in forms:
            x -= w
            if x < 0:
                break
        ea_kw = dict(update=update and not in_sub, avoid=avoid)
        if in_sub:
            ea_kw['regs'] = ()

        def dst_ok(*ds):
            fam = set()
            for d in ds:
                f = family(d)
                if f & busy or f & fam:
                    return False
                fam |= f
            return True

        if form == 'none':
            return '', [], {}, set(), 0, set()
        if form == 'imm':
            D = rng.choice(MOVE_REGS)
            if not dst_ok(D):
                raise Reject()
            v = rng.getrandbits(8)
            agw = {}
            if D[0] in 'rn':
                agw[D] = v
            return '#$%X,%s' % (v, D), [], agw, set(), 0, {D}
        if form == 'reg':
            S, D = rng.choice(MOVE_REGS), rng.choice(MOVE_REGS)
            if not dst_ok(D):
                raise Reject()
            agw = {}
            if D[0] in 'rn':
                agw[D] = ('copy', S) if S[0] in 'rn' else None
            return '%s,%s' % (S, D), [], agw, set(), 0, {D}
        if form == 'upd':
            mode = rng.choice(['+n', '-n', '+', '-'])
            cand = [i for i in range(8) if i not in avoid and self.known(i, mode in ('+n', '-n'))]
            if not cand or in_sub or not update:
                raise Reject()
            i = rng.choice(cand)
            fx = self.rn_access('x', False, i, mode)
            if not self.try_fx(fx, lambda s, a, w: True):
                raise Reject()
            t = self.MODE_TEXT[mode]
            return t % ((i, i) if t.count('%') == 2 else (i,)), [fx], {}, {i}, 0, set()
        if form in ('x', 'y'):
            write_mem = rng.random() < 0.45
            R = rng.choice(MOVE_REGS)
            txt, fx, words, rn, iv = self.ea(form, write_mem, imm=not write_mem, **ea_kw)
            if write_mem:
                if txt.startswith('#'):
                    raise Reject()
                agw = {}
                t = '%s,%s' % (R, txt)
                wr = set()
            else:
                if not dst_ok(R):
                    raise Reject()
                agw = {}
                if R[0] in 'rn':
                    agw[R] = (iv & 0xFFFF) if iv is not None else None
                t = '%s,%s' % (txt, R)
                wr = {R}
            return t, [fx] if fx else [], agw, {rn} if rn is not None else set(), words - 1, wr
        if form == 'l':
            L = rng.choice(['a10', 'b10', 'x', 'y', 'a', 'b', 'ab', 'ba'])
            write_mem = rng.random() < 0.45
            txt, fx, words, rn, iv = self.ea('x', write_mem, **ea_kw)
            if write_mem and not self.try_fx(lambda st, f=fx: [(s, a, w) for s0, a, w in f(st) for s in 'xy']):
                raise Reject()
            txt = 'l' + txt[1:]
            if write_mem:
                t = '%s,%s' % (L, txt)
                wr = set()
            else:
                if not dst_ok(L):
                    raise Reject()
                t = '%s,%s' % (txt, L)
                wr = {L}
            fx2 = (lambda st, f=fx: [(s, a, w) for _, a, w in f(st) for s in 'xy'])
            return t, [fx2], {}, {rn} if rn is not None else set(), words - 1, wr
        if form == 'xr':                                # X:R
            S2, D2 = rng.choice(ACC), rng.choice(['y0', 'y1'])
            write_mem = rng.random() < 0.4
            R1 = rng.choice(['x0', 'x1', 'a', 'b'])
            txt, fx, words, rn, iv = self.ea('x', write_mem, imm=not write_mem, **ea_kw)
            if write_mem:
                if txt.startswith('#') or not dst_ok(D2):
                    raise Reject()
                t = '%s,%s %s,%s' % (R1, txt, S2, D2)
                wr = {D2}
            else:
                if not dst_ok(R1, D2):
                    raise Reject()
                t = '%s,%s %s,%s' % (txt, R1, S2, D2)
                wr = {R1, D2}
            words = 2 if '(' not in txt else 1          # (X:R's absolute: always the long form)
            return t, [fx] if fx else [], {}, {rn} if rn is not None else set(), words - 1, wr
        if form == 'ry':                                # R:Y
            S1, D1 = rng.choice(ACC), rng.choice(['x0', 'x1'])
            write_mem = rng.random() < 0.4
            R2 = rng.choice(['y0', 'y1', 'a', 'b'])
            txt, fx, words, rn, iv = self.ea('y', write_mem, imm=not write_mem, **ea_kw)
            if write_mem:
                if txt.startswith('#') or not dst_ok(D1):
                    raise Reject()
                t = '%s,%s %s,%s' % (S1, D1, R2, txt)
                wr = {D1}
            else:
                if not dst_ok(D1, R2):
                    raise Reject()
                t = '%s,%s %s,%s' % (S1, D1, txt, R2)
                wr = {D1, R2}
            words = 2 if '(' not in txt else 1
            return t, [fx] if fx else [], {}, {rn} if rn is not None else set(), words - 1, wr
        if form == 'xy':
            if in_sub or not ea_kw['update'] and rng.random() < 0.5:
                raise Reject()
            bank = rng.randrange(2)
            xw, yw = rng.random() < 0.35, rng.random() < 0.35
            tx, fxx, rx = self.xy_ea('x', xw, bank, avoid)
            ty, fxy, ry = self.xy_ea('y', yw, 1 - bank, avoid)
            if not ea_kw['update'] and ('+' in tx or '-' in tx or '+' in ty or '-' in ty):
                raise Reject()
            R1, R2 = rng.choice(['x0', 'x1', 'a', 'b']), rng.choice(['y0', 'y1', 'a', 'b'])
            wd = ([] if xw else [R1]) + ([] if yw else [R2])
            if not dst_ok(*wd):
                raise Reject()
            a = ('%s,%s' % (R1, tx)) if xw else ('%s,%s' % (tx, R1))
            b = ('%s,%s' % (R2, ty)) if yw else ('%s,%s' % (ty, R2))
            return a + ' ' + b, [fxx, fxy], {}, {rx, ry}, 0, set(wd)
        # class II: A,X:ea X0,A / Y0,A A,Y:ea
        A = rng.choice(ACC)
        if not dst_ok(A):
            raise Reject()
        if not ea_kw['update'] and in_sub:
            raise Reject()
        if rng.random() < 0.5:                          # (register indirect only: ASM56000)
            txt, fx, words, rn, iv = self.ea('x', True, absolute=False, **ea_kw)
            t = '%s,%s x0,%s' % (A, txt, A)
        else:
            txt, fx, words, rn, iv = self.ea('y', True, absolute=False, **ea_kw)
            t = 'y0,%s %s,%s' % (A, A, txt)
        return t, [fx], {}, {rn} if rn is not None else set(), words - 1, {A}

    def agu_writes(self, agw):
        """AGU registers a move writes: the generator's knowledge after it"""
        for name, v in agw.items():
            i = int(name[1])
            arr = self.agu.r if name[0] == 'r' else self.agu.n if name[0] == 'n' else self.agu.m
            if isinstance(v, tuple):
                src = v[1]
                if src[0] in 'rnm':
                    sarr = self.agu.r if src[0] == 'r' else self.agu.n if src[0] == 'n' else self.agu.m
                    v = sarr[int(src[1])]
                else:
                    v = None
            arr[i] = v

    def apply(self, fxs):
        for fx in fxs:
            fx(self.agu)

    def op_alu(self, in_sub=False, update=True, avoid=()):
        for _ in range(20):
            try:
                text, dest = self.alu()
                mt, fxs, agw, use, words, wr = self.pmove(dest, in_sub, update, avoid)
            except Reject:
                continue
            if text == 'move' and not mt:
                continue
            self.apply(fxs)
            ins = Ins(text + ('  ' + mt if mt else ''), fx=self.chain(fxs), aguw=set(agw), aguu=use,
                      words=1 + words)
            self.agu_writes(agw)
            return ins
        raise Reject()

    @staticmethod
    def chain(fxs):
        if not fxs:
            return None

        def fx(st, fxs=tuple(fxs)):
            out = []
            for f in fxs:
                out += f(st)
            return out
        return fx

    # ---- the other instructions ----
    def op_bit(self, in_sub=False, update=True, avoid=(), top=True):
        rng = self.rng
        op = rng.choice(['bset', 'bclr', 'bchg', 'btst'])
        bit = rng.randrange(24)
        k = rng.random()
        write = op != 'btst'
        if k < 0.5:                                     # memory
            space = rng.choice('xy')
            kw = dict(update=update and not in_sub, avoid=avoid)
            if in_sub:
                kw['regs'] = ()
            txt, fx, words, rn, iv = self.ea(space, write, **kw)
            self.apply([fx])
            return Ins('%s #%d,%s' % (op, bit, txt), fx=fx, aguu={rn} if rn is not None else set(), words=words)
        if k < 0.6:                                     # pp: BCR, IPR's peripheral fields, Y: I/O
            c = rng.random()
            if c < 0.4:
                return Ins('%s #%d,y:<<$%X' % (op, bit, rng.randrange(0xFFC0, 0x10000)))
            if c < 0.7:
                return Ins('%s #%d,x:<<$FFFE' % (op, rng.randrange(16)))
            return Ins('%s #%d,x:<<$FFFF' % (op, rng.randrange(10, 16)))
        # registers
        regs = list(MOVE_REGS) + ['m%d' % i for i in range(8)]
        if top:
            regs += ['sr', 'omr', 'la', 'lc', 'sp', 'ssl', 'ssh'] * 2
        R = rng.choice(regs)
        aguw = set()
        ctrlw = set()
        if R in ('sr',):
            bit = rng.choice([0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14])
            if bit in (10, 11) and write:
                raise Reject()                          # (the scaling mode: S1:S0 = 11 is reserved)
        elif R == 'omr':
            bit = rng.choice([2, 3, 4, 5, 6, 7])
        elif R == 'sp':
            if not write:
                bit = rng.randrange(6)
            else:
                bit = rng.randrange(4)
                nsp = {'bset': self.sp | (1 << bit), 'bclr': self.sp & ~(1 << bit), 'bchg': self.sp ^ (1 << bit)}[op]
                if not (1 <= nsp <= 12):
                    raise Reject()
                self.sp = nsp
        elif R in ('ssh',):
            # read pops, write pushes: BTST pops; the others pop then push
            if self.sp < 2:
                raise Reject()
            if op == 'btst':
                self.sp -= 1
        elif R in ('la', 'lc', 'ssl'):
            bit = rng.randrange(16)
        elif R[0] in 'rnm':
            bit = rng.randrange(16)
            if write:
                i = int(R[1])
                arr = self.agu.r if R[0] == 'r' else self.agu.n if R[0] == 'n' else self.agu.m
                if arr[i] is not None:
                    v = arr[i]
                    v = {'bset': v | (1 << bit), 'bclr': v & ~(1 << bit), 'bchg': v ^ (1 << bit)}[op]
                    arr[i] = v
                    if R[0] == 'm' and not (v == 0xFFFF or v < 0x8000):
                        arr[i] = None
                aguw.add(R)
        if R in CTRL and write:
            ctrlw.add(R)
        return Ins('%s #%d,%s' % (op, bit, R), aguw=aguw, ctrlw=ctrlw, ctrlr={R} if R in CTRL else set(),
                   reads_ssh=R == 'ssh')

    def op_tcc(self):
        rng = self.rng
        cc = rng.choice(CCS)
        D = rng.choice(ACC)
        S = rng.choice([other(D), 'x0', 'y0', 'x1', 'y1'])
        if rng.random() < 0.5:
            rs, rd = rng.randrange(8), rng.randrange(8)
            if self.agu.r[rs] != self.agu.r[rd]:
                self.agu.r[rd] = None
            return Ins('t%s %s,%s r%d,r%d' % (cc, S, D, rs, rd), aguw={'r%d' % rd})
        return Ins('t%s %s,%s' % (cc, S, D))

    def op_lua(self, avoid=()):
        rng = self.rng
        mode = rng.choice(['+n', '-n', '+', '-'])
        cand = [i for i in range(8) if i not in avoid and self.known(i, mode in ('+n', '-n'))]
        i = rng.choice(cand) if cand else rng.randrange(8)
        dst = rng.choice(['r', 'n']) + str(rng.randrange(8))
        st = self.agu.copy()
        try:
            self.rn_access('x', False, i, mode)(st)
            v = st.r[i]
        except Unknown:
            v = None
        t = self.MODE_TEXT[mode]
        self.agu_writes({dst: v})
        return Ins('lua %s,%s' % (t % ((i, i) if t.count('%') == 2 else (i,)), dst), aguw={dst}, aguu={i})

    def op_movec(self, top):
        rng = self.rng
        k = rng.random()
        cregs = ['m%d' % i for i in range(8)]
        reads = cregs + ['sr', 'omr', 'sp', 'la', 'lc', 'ssl'] + (['ssh'] if top and self.sp >= 2 else [])
        if k < 0.35:                                    # from a control register
            S = rng.choice(reads)
            if S == 'ssh':
                self.sp -= 1
            if rng.random() < 0.5:
                D = rng.choice(MOVE_REGS)
                agw = {D: ('copy', S) if S[0] == 'm' else None} if D[0] in 'rn' else {}
                self.agu_writes(agw)
                return Ins('movec %s,%s' % (S, D), aguw=set(agw), ctrlr={S}, reads_ssh=S == 'ssh')
            space = rng.choice('xy')
            txt, fx, words, rn, iv = self.ea(space, True, update=top, regs=range(8) if top else ())
            self.apply([fx])
            return Ins('movec %s,%s' % (S, txt), fx=fx, aguu={rn} if rn is not None else set(), ctrlr={S},
                       words=words, reads_ssh=S == 'ssh')
        # to a control register
        D = rng.choice(cregs * 2 + (['la', 'lc', 'ssl', 'sp', 'ssh', 'sr', 'omr'] if top else []))
        if D == 'ssh' and self.sp >= 13:
            raise Reject()
        val = None
        if D[0] == 'm':
            val = rng.choice([0xFFFF, 0, rng.randrange(1, 0x40), rng.randrange(1, 0x100)])
        elif D == 'sp':
            val = rng.randrange(1, 10)
        elif D == 'sr':
            val = 0x0300 | rng.choice([0, 0x400, 0x800]) | rng.getrandbits(7) | rng.choice([0, 0x80, 0x1000, 0x4000])
        elif D == 'omr':
            val = (self.omr & 3) | rng.choice([0, 4, 0x40, 0x80, 0x38])
        else:
            val = rng.getrandbits(16)
        src = rng.random()
        if src < 0.35 and val < 0x100 and D not in ('sr',):
            t = 'movec #$%X,%s' % (val, D)
        elif src < 0.7:
            t = 'movec #$%X,%s' % (val, D) if val >= 0x100 else 'movec #>$%X,%s' % (val, D)
        else:                                           # through memory: write a word, then read it back
            raise Reject()
        if D == 'sp':
            self.sp = val
        if D == 'ssh':
            self.sp += 1
        if D[0] == 'm':
            self.agu.m[int(D[1])] = val
        return Ins(t, aguw={D} if D[0] == 'm' else set(), ctrlw={D} if D in CTRL else set(),
                   words=2 if '>' in t or val >= 0x100 else 1)

    def op_movec_mem(self, top):
        """MOVEC from memory into a control register: a known word written first"""
        rng = self.rng
        D = rng.choice(['m%d' % i for i in range(8)] + (['la', 'lc', 'sp', 'sr', 'omr'] if top else []))
        if D[0] == 'm':
            val = rng.choice([0xFFFF, 0, rng.randrange(1, 0x40)])
        elif D == 'sp':
            val = rng.randrange(1, 10)
        elif D == 'sr':
            val = 0x0300 | rng.choice([0, 0x400, 0x800]) | rng.getrandbits(7)
        elif D == 'omr':
            val = (self.omr & 3) | rng.choice([0, 4, 0x40])
        else:
            val = rng.getrandbits(16)
        val |= rng.getrandbits(8) << 16                 # (the high byte: dropped)
        space = rng.choice('xy')
        addr = rng.randrange(COUNT_CELLS, 0x40)
        out = [Ins('move #>$%06X,x0' % val, words=2), Ins('move x0,%s:$%X' % (space, addr))]
        if D == 'sp':
            self.sp = val & 0xF
        if D[0] == 'm':
            self.agu.m[int(D[1])] = val & 0xFFFF
        out.append(Ins('movec %s:$%X,%s' % (space, addr, D), aguw={D} if D[0] == 'm' else set(),
                       ctrlw={D} if D in CTRL else set()))
        return out

    def op_movem(self, top):
        rng = self.rng
        write_mem = rng.random() < 0.5
        txt, fx, words, rn, iv = self.ea('p', write_mem, update=top, regs=range(8) if top else ())
        self.apply([fx])
        if write_mem:
            S = rng.choice(list(MOVE_REGS) + ['m%d' % rng.randrange(8), 'sr', 'omr', 'la', 'lc', 'sp', 'ssl'])
            return Ins('movem %s,%s' % (S, txt), fx=fx, aguu={rn} if rn is not None else set(), words=words,
                       ctrlr={S} if S in CTRL else set())
        D = rng.choice(MOVE_REGS)
        agw = {D: None} if D[0] in 'rn' else {}
        self.agu_writes(agw)
        return Ins('movem %s,%s' % (txt, D), fx=fx, aguw=set(agw), aguu={rn} if rn is not None else set(),
                   words=words)

    def op_movep(self, top):
        rng = self.rng
        k = rng.random()
        c = rng.random()
        if c < 0.6:
            pp, pw_ok = 'y:<<$%X' % rng.randrange(0xFFC0, 0x10000), True
        elif c < 0.8:
            pp, pw_ok = 'x:<<$FFFE', True                 # BCR
        else:
            pp, pw_ok = 'x:<<$FFFF', False                # IPR (written below only with safe values)
        if k < 0.3:                                     # registers
            if rng.random() < 0.5:
                if not pw_ok:
                    return Ins('movep #$%X,%s' % (rng.getrandbits(16) & 0xFC00, pp), words=2)
                S = rng.choice(list(MOVE_REGS) + ['m%d' % rng.randrange(8), 'la', 'lc', 'sr', 'omr', 'sp', 'ssl'])
                if 'FFFE' in pp and S not in DATA:
                    S = rng.choice(DATA)
                return Ins('movep %s,%s' % (S, pp), ctrlr={S} if S in CTRL else set())
            D = rng.choice(MOVE_REGS)
            agw = {D: None} if D[0] in 'rn' else {}
            self.agu_writes(agw)
            return Ins('movep %s,%s' % (pp, D), aguw=set(agw))
        space = rng.choice('xyp')
        to_pp = rng.random() < 0.5
        if to_pp and not pw_ok:
            return Ins('movep #$%X,%s' % (rng.getrandbits(16) & 0xFC00, pp), words=2)
        if to_pp and 'FFFE' in pp:                      # BCR: modest wait states
            v = rng.choice([0, 0x1111, 0x0001, 0x0010, 0x0100, 0x1000, 0x2132, rng.getrandbits(16) & 0x3333])
            return Ins('movep #$%X,%s' % (v, pp), words=2)
        txt, fx, words, rn, iv = self.ea(space, not to_pp, imm=to_pp and space != 'p', update=top,
                                         regs=range(8) if top else ())
        if fx:
            self.apply([fx])
        t = 'movep %s,%s' % (txt, pp) if to_pp else 'movep %s,%s' % (pp, txt)
        return Ins(t, fx=fx, aguu={rn} if rn is not None else set(), words=2 if '(' not in txt else 1)

    def op_ccr(self):
        rng = self.rng
        if rng.random() < 0.5:
            return Ins('andi #$%X,ccr' % rng.getrandbits(8))
        return Ins('ori #$%X,ccr' % rng.getrandbits(7))

    def op_mr(self):
        """ANDI/ORI MR: the scaling mode, the mask, reserved bits; never T or LF"""
        rng = self.rng
        if rng.random() < 0.5:
            return Ins('andi #$%X,mr' % (rng.getrandbits(8) | 0x80), ctrlw={'sr'})
        v = rng.choice([0x04, 0x08, 0x10, 0x40, 0x01, 0x02, 0x03, 0x50])
        return Ins('ori #$%X,mr' % v, ctrlw={'sr'})

    def op_omr(self):
        rng = self.rng
        if rng.random() < 0.5:
            v = rng.getrandbits(8) | 3
            self.omr &= v
            return Ins('andi #$%X,omr' % v, ctrlw={'omr'})
        v = rng.choice([0x04, 0x40, 0x80, 0x08, 0x30])
        self.omr |= v
        return Ins('ori #$%X,omr' % v, ctrlw={'omr'})

    def op_stack(self):
        """SSH/SSL/SP at the top level"""
        rng = self.rng
        k = rng.random()
        if k < 0.3 and self.sp >= 2:
            self.sp -= 1
            D = rng.choice(list(MOVE_REGS))
            agw = {D: None} if D[0] in 'rn' else {}
            self.agu_writes(agw)
            return Ins('movec ssh,%s' % D, aguw=set(agw), reads_ssh=True)
        if k < 0.55 and self.sp <= 12:
            self.sp += 1
            return Ins('movec %s,ssh' % rng.choice(MOVE_REGS), ctrlw={'ssh'})
        if k < 0.75:
            return Ins('movec %s,ssl' % rng.choice(MOVE_REGS), ctrlw={'ssl'})
        if k < 0.85:
            return Ins('movec ssl,%s' % rng.choice(DATA), ctrlr={'ssl'})
        self.sp = rng.randrange(1, 10)
        return Ins('movec #%d,sp' % self.sp, ctrlw={'sp'})

    def op_div(self):
        rng = self.rng
        out = []
        if rng.random() < 0.5:
            out.append(Ins(rng.choice(['andi #$FE,ccr', 'ori #$01,ccr', 'abs a', 'tst b'])))
        if rng.random() < 0.6:
            out.append(Ins('rep #%d' % rng.choice([24, 24, 8, 3, 1, 25, 48]), kind='rep'))
        out.append(Ins('div %s,%s' % (rng.choice(DATA), rng.choice(ACC))))
        return out

    def op_norm(self):
        rng = self.rng
        out = []
        i = rng.randrange(8)
        if rng.random() < 0.6:
            out.append(Ins('tst %s' % rng.choice(ACC)))
        if rng.random() < 0.5:
            out.append(Ins('rep #%d' % rng.choice([0x2F, 0x2F, 2, 5, 24, 0x38]), kind='rep'))
        out.append(Ins('norm r%d,%s' % (i, rng.choice(ACC)), aguw={'r%d' % i}))
        self.agu.r[i] = None
        return out

    def op_rnd(self):
        return Ins('rnd %s' % self.rng.choice(ACC))

    def label(self):
        self.labels += 1
        return 'L%d' % self.labels

    # ---- structure ----
    def pick(self, allowed):
        w = {k: v for k, v in self.weights.items() if k in allowed}
        tot = sum(w.values())
        x = self.rng.random() * tot
        for k, v in w.items():
            x -= v
            if x < 0:
                return k
        return 'alu'

    SIMPLE = ('alu', 'agu', 'bit', 'tcc', 'lua', 'ccr', 'rnd', 'div', 'norm')

    def simple(self, ctx, avoid=()):
        """One or a few instructions of no control flow; ctx: 'top', 'loop', 'skip', 'sub', 'rep'"""
        top = ctx == 'top'
        update = ctx in ('top', 'loop', 'rep')
        allowed = set(self.SIMPLE) | ({'movec', 'movem', 'movep', 'mr', 'omr', 'stack'} if top else
                                      {'movec', 'movem', 'movep'})
        if ctx in ('skip', 'sub'):
            allowed -= {'lua', 'norm', 'div'}
        if ctx == 'rep':
            allowed = {'alu', 'agu', 'bit', 'tcc', 'lua', 'ccr', 'rnd'}
        for _ in range(30):
            k = self.pick(allowed)
            try:
                if k in ('alu', 'agu', 'rnd') or k not in self.weights:
                    if k == 'rnd':
                        return [self.op_rnd()]
                    return [self.op_alu(in_sub=ctx == 'sub', update=update, avoid=avoid)]
                if k == 'bit':
                    return [self.op_bit(in_sub=ctx == 'sub', update=update, avoid=avoid, top=top)]
                if k == 'tcc':
                    return [self.op_tcc()]
                if k == 'lua':
                    return [self.op_lua(avoid)]
                if k == 'ccr':
                    return [self.op_ccr()]
                if k == 'div':
                    r = self.op_div()
                    return r if ctx != 'rep' else r[-1:]
                if k == 'norm':
                    r = self.op_norm()
                    return r if ctx != 'rep' else r[-1:]
                if k == 'movec':
                    if top and self.rng.random() < 0.25:
                        return self.op_movec_mem(top)
                    return [self.op_movec(top)]
                if k == 'movem':
                    return [self.op_movem(top)]
                if k == 'movep':
                    return [self.op_movep(top)]
                if k == 'mr':
                    return [self.op_mr()]
                if k == 'omr':
                    return [self.op_omr()]
                if k == 'stack':
                    return [self.op_stack()]
            except Reject:
                continue
        return [Ins('nop')]

    def seed_pointer(self):
        """A known pointer again (R, N or M loaded with a value from the windows)"""
        rng = self.rng
        i = rng.randrange(8)
        k = rng.random()
        if k < 0.6:
            v = rng.randrange(0x10, 0x1F0)
            self.agu.r[i] = v
            return Ins(('move #$%X,r%d' if v < 0x100 else 'move #>$%X,r%d') % (v, i), aguw={'r%d' % i},
                       words=1 if v < 0x100 else 2)
        if k < 0.8:
            v = rng.choice([1, 2, 3, 4, 8, 0x10, -1, -2, -5, 0x20])
            self.agu.n[i] = v & 0xFFFF
            return Ins(('move #$%X,n%d' if 0 <= v < 0x100 else 'move #>$%X,n%d') % (v & 0xFFFF, i),
                       aguw={'n%d' % i}, words=1 if 0 <= v < 0x100 else 2)
        v = rng.choice([0xFFFF, 0, 3, 7, 15, 31, 4, 20])
        self.agu.m[i] = v
        if self.agu.n[i] is not None and v not in (0, 0xFFFF) and abs(s16(self.agu.n[i])) > v + 1:
            self.agu.n[i] = None                        # (an offset past the modulus: unpredictable)
        return Ins('movec #$%X,m%d' % (v, i) if v < 0x100 else 'movec #>$%X,m%d' % (v, i), aguw={'m%d' % i},
                   words=1 if v < 0x100 else 2)

    def block(self, ctx, n, depth=0):
        """n items in context ctx; returns a list of Ins"""
        out = []
        for _ in range(n):
            out += self.item(ctx, depth)
        return out

    def item(self, ctx, depth):
        rng = self.rng
        structural = {'do', 'rep', 'jcc', 'jsr', 'jbit', 'enddo', 'jmpr'}
        allowed = set(self.weights)
        if ctx == 'skip':
            allowed -= {'do', 'jsr', 'jbit', 'jcc', 'enddo', 'jmpr'}
        if ctx == 'loop':
            allowed -= {'jsr', 'jmpr'}
            if depth >= 2:
                allowed -= {'do'}
        if ctx == 'sub':
            allowed &= set(self.SIMPLE) - {'lua', 'norm', 'div'}
        if rng.random() < 0.08 and ctx in ('top', 'loop'):
            return [self.seed_pointer()]
        k = self.pick(allowed)
        if k not in structural:
            return self.simple(ctx)
        try:
            if k == 'rep':
                return self.rep(ctx)
            if k == 'do':
                return self.do_loop(ctx, depth)
            if k == 'jcc':
                return self.skip(ctx, depth)
            if k == 'jbit':
                return self.skip(ctx, depth, jbit=True)
            if k == 'jsr':
                return self.call()
            if k == 'enddo':
                return self.do_loop(ctx, depth, enddo=True) if ctx in ('top', 'loop') and depth < 2 else \
                    self.simple(ctx)
            if k == 'jmpr':
                return self.jump_reg()
        except Reject:
            pass
        return self.simple(ctx)

    def rep(self, ctx):
        rng = self.rng
        k = rng.random()
        if k < 0.6:
            n = rng.choice([1, 2, 3, 4, 5, 7, 0x80, 0xBD, 0x41, 0x100, 0xC3])
            head = [Ins('rep #$%X' % n, kind='rep')]
        elif k < 0.75:
            a = rng.randrange(COUNT_CELLS)
            sp = rng.choice('xy')
            n = self.mem[sp][a] & 0xFFFF
            head = [Ins('rep %s:$%X' % (sp, a), kind='rep')]
        else:
            n = rng.randrange(1, 6)
            R = rng.choice(['x0', 'x1', 'y0', 'y1', 'a1', 'b1'])     # (A, B: scaled, limited)
            v = n | (rng.getrandbits(8) << 16)
            head = [Ins('move #>$%06X,%s' % (v, R), words=2), Ins('rep %s' % R, kind='rep')]
        save = self.agu.copy()
        save_sp = self.sp
        for _ in range(10):
            self.agu = save.copy()
            self.sp = save_sp
            body = self.simple('rep')
            if len(body) != 1 or body[0].words != 1 or body[0].aguw & self.aguu_names(body[0]):
                continue
            ins = body[0]
            if ins.fx and n > 1:
                st = self.agu.copy()
                try:
                    ok = all(in_window(s, a, w) for _ in range(n - 1) for s, a, w in ins.fx(st))
                except Unknown:
                    ok = False
                if not ok:
                    continue
                self.agu = st
            if ins.aguw or ins.ctrlw:
                continue
            if ins.fx:                                  # (a loop around it replays all n)
                ins.fx = (lambda st, f=ins.fx, n=n: [x for _ in range(n) for x in f(st)])
            return head + [ins]
        self.agu = save
        self.sp = save_sp
        raise Reject()

    @staticmethod
    def aguu_names(ins):
        return {'%s%d' % (p, i) for i in ins.aguu for p in 'rnm'}

    def do_loop(self, ctx, depth, enddo=False):
        rng = self.rng
        k = rng.random()
        end = self.label()
        if k < 0.6:
            n = rng.choice([1, 2, 3, 4, 2, 3, 0x81, 0xBD, 0x103])
            head = [Ins('do #$%X,%s' % (n, end), kind='do', words=2)]
        elif k < 0.75:
            a = rng.randrange(COUNT_CELLS)
            sp = rng.choice('xy')
            n = self.mem[sp][a] & 0xFFFF
            head = [Ins('do %s:$%X,%s' % (sp, a, end), kind='do', words=2)]
        else:
            n = rng.randrange(1, 5)
            R = rng.choice(['x0', 'x1', 'y0', 'y1', 'a1', 'b1', 'r%d' % rng.randrange(8),
                            'n%d' % rng.randrange(8)])
            if R[0] in 'rn':
                head = [Ins('move #$%X,%s' % (n, R), aguw={R}), Ins('nop')]
                self.agu_writes({R: n})
            else:
                v = n | (rng.getrandbits(8) << 16 if R in DATA + ('a1', 'b1') else 0)
                head = [Ins('move #>$%06X,%s' % (v, R), words=2)]
            head.append(Ins('do %s,%s' % (R, end), kind='do', words=2))
        big = n > 6
        save = self.agu.copy()
        save_sp = self.sp
        for _ in range(8):
            self.agu = save.copy()
            self.sp = save_sp
            body_n = rng.randrange(1, 4)
            if big:
                body = []
                for _ in range(body_n):
                    body += self.simple('skip')         # (no AGU updates in long loops)
            elif enddo:
                skip = self.label()
                body = self.block('skip', rng.randrange(0, 2))
                body += [Ins('j%s %s' % (rng.choice(CCS), skip), kind='flow'), Ins('enddo', kind='enddo'),
                         Ins('jmp %s' % end, kind='flow'), Ins(skip + ':', kind='label')]
                body += self.block('skip', rng.randrange(1, 3))
            else:
                body = self.block('loop', body_n, depth + 1)
            body = [b for b in body]
            if not body or not self.loop_end_ok(body):
                body.append(Ins('nop'))
                if not self.loop_end_ok(body):
                    continue
            ops = [b for b in body if b.kind not in ('label',)]
            # the first instruction after the last (the loop's turn) must not use an AGU register it wrote
            if self.agu_hazard(ops[-1], ops[0]):
                body.append(Ins('nop'))
            # the rest of the passes: their addresses in the windows
            fxs = [b.fx for b in body if b.fx]
            st = self.agu.copy()
            try:
                ok = all(in_window(s, a, w) for _ in range(n - 1) for f in fxs for s, a, w in f(st))
            except Unknown:
                ok = False
            if not ok:
                continue
            self.agu = st
            if enddo or any(b.kind in ('flow',) for b in body):
                self.agu.merge(save)
                self.agu.merge(st)
            return head + body + [Ins(end + ':', kind='label')]
        self.agu = save
        self.sp = save_sp
        raise Reject()

    def loop_end_ok(self, body):
        """The manual's restrictions near a loop's end (LA-2, LA-1, LA) [A.9.1]"""
        ops = [b for b in body if b.kind != 'label']
        if not ops:
            return False
        last = ops[-1]
        if last.kind in ('flow', 'rep', 'do', 'enddo', 'label'):
            return False
        tail = ops[-3:]
        for b in tail:
            # (SR, LA, LC, SP, SSL read at LA-1 and LA see the loop's end on its last pass in SIM56000)
            if b.kind == 'do' or b.ctrlw or b.reads_ssh or b.ctrlr & {'lc', 'sp', 'ssl', 'ssh', 'sr', 'la'}:
                return False
        # (REP at LA-2 repeating a multi-cycle instruction ends the loop early in SIM56000)
        if len(ops) >= 3 and ops[-3].kind == 'rep':
            return False
            if b.kind == 'flow' and b is not ops[-3] if len(ops) >= 3 else b.kind == 'flow':
                return False
        # a nested loop must not end at the same address: its label right before the end
        if body[-1].kind == 'label':
            return False
        return True

    @staticmethod
    def agu_hazard(prev, nxt):
        used = {'%s%d' % (p, i) for i in nxt.aguu for p in 'rnm'}
        return bool(prev.aguw & used)

    def skip(self, ctx, depth, jbit=False):
        """A forward conditional jump over a block"""
        rng = self.rng
        lbl = self.label()
        if jbit:
            op = rng.choice(['jclr', 'jset'])
            bit = rng.randrange(24)
            k = rng.random()
            if k < 0.35:
                opnd = rng.choice(DATA + ACC + ('a1', 'b0', 'r%d' % rng.randrange(8), 'n%d' % rng.randrange(8),
                                                'm%d' % rng.randrange(8), 'sr', 'omr', 'la', 'lc', 'ssl', 'sp'))
                if opnd in ('sr', 'omr', 'la', 'lc', 'ssl', 'sp'):
                    bit = rng.randrange(16)
                aguu = set()
            elif k < 0.5:
                opnd = rng.choice(['x:<<$FFFE', 'x:<<$FFFF', 'y:<<$%X' % rng.randrange(0xFFC0, 0x10000)])
                aguu = set()
            else:
                txt, fx, words, rn, iv = self.ea(rng.choice('xy'), False, absolute=False, update=ctx == 'top')
                self.apply([fx])
                opnd = txt
                aguu = {rn}
                if rn is None or rng.random() < 0.5:
                    opnd = '%s:$%X' % (rng.choice('xy'), rng.randrange(0, 0x40))
                    aguu = set()
            head = Ins('%s #%d,%s,%s' % (op, bit, opnd, lbl), kind='flow', words=2, aguu=aguu)
        else:
            cc = rng.choice(CCS + ('',))
            if cc == '':
                head = Ins('jmp %s' % lbl, kind='flow', words=1)
            else:
                head = Ins('j%s %s%s' % (cc, rng.choice(['', '', '>']), lbl), kind='flow')
        save = self.agu.copy()
        save_sp = self.sp
        body = self.block('skip', rng.randrange(1, 4), depth)
        if self.sp != save_sp:
            self.sp = save_sp
            body = [Ins('nop')]
        self.agu.merge(save)
        return [head] + body + [Ins(lbl + ':', kind='label')]

    def call(self):
        """JSR/JScc/JSCLR/JSSET to a subroutine (built once, after the jump over them)"""
        rng = self.rng
        if not self.subs or (len(self.subs) < 3 and rng.random() < 0.5):
            name = 'S%d' % len(self.subs)
            save_sp = self.sp
            body = self.block('sub', rng.randrange(1, 4))
            self.sp = save_sp
            ret = 'rts'
            if rng.random() < 0.25:
                ret = 'rti'
            # the restrictions before RTS/RTI [A.9.4]
            if body and (body[-1].ctrlw or body[-1].reads_ssh or (ret == 'rti' and (
                    body[-1].text.startswith(('andi', 'ori'))))):
                body.append(Ins('nop'))
            self.subs.append((name, body + [Ins(ret, kind='flow')]))
        name = rng.choice(self.subs)[0]
        if self.sp >= 13:
            raise Reject()
        k = rng.random()
        if k < 0.4:
            return [Ins('jsr %s%s' % (rng.choice(['', '>']), name), kind='flow')]
        if k < 0.75:
            return [Ins('js%s %s' % (rng.choice(CCS), name), kind='flow')]
        op = rng.choice(['jsclr', 'jsset'])
        opnd = rng.choice(list(DATA + ACC) + ['x:$%X' % rng.randrange(0x40), 'y:$%X' % rng.randrange(0x40),
                                              'x:<<$FFFE', 'y:<<$%X' % rng.randrange(0xFFC0, 0x10000)])
        return [Ins('%s #%d,%s,%s' % (op, rng.randrange(24), opnd, name), kind='flow', words=2)]

    def jump_reg(self):
        """JMP/Jcc/JSR through a register loaded with the target"""
        rng = self.rng
        i = rng.randrange(8)
        lbl = self.label()
        out = [Ins('move #%s,r%d' % (lbl, i), aguw={'r%d' % i}, words=2)]
        self.agu.r[i] = None
        save = self.agu.copy()
        fill = self.simple('skip', avoid={i})
        if any('r%d' % i in b.aguw for b in fill):      # (the filler must not load the target's register)
            fill = [Ins('nop')]
        out += fill
        mode = rng.choice(['(r%d)', '(r%d)', '(r%d)+', '(r%d)-'])
        cc = rng.choice(['mp'] + ['%s' % c for c in CCS])
        out.append(Ins('j%s %s' % (cc, mode % i), kind='flow', aguu={i}))
        out += self.block('skip', rng.randrange(1, 3))
        out.append(Ins(lbl + ':', kind='label'))
        self.agu.merge(save)
        return out

    def program(self, n):
        main = self.block('top', n)
        code = []
        if self.subs:
            code.append('jmp main')
            for name, body in self.subs:
                code.append(name + ':')
                code += [b.text for b in body]
            code.append('main:')
        code += [b.text for b in self.fix_hazards(main)]
        return code

    def fix_hazards(self, ins):
        """A NOP between an AGU register's write and its use for addressing; DO restrictions [A.9.2-A.9.5]"""
        out = []
        prev = None
        for b in ins:
            if b.kind == 'label':
                out.append(b)
                continue
            if prev is not None:
                need = self.agu_hazard(prev, b)
                if b.kind == 'do' and (prev.ctrlw & {'la', 'lc', 'ssh', 'ssl', 'sp'} or prev.reads_ssh):
                    need = True
                if b.kind == 'enddo' and (prev.ctrlw or prev.reads_ssh or prev.kind == 'rep'):
                    need = True
                if (b.reads_ssh or b.ctrlr & {'ssh', 'ssl'}) and 'sp' in prev.ctrlw:
                    need = True
                if 'omr' in prev.ctrlw:
                    need = True                         # (the fetch map changes two instructions on)
                if need and prev.kind != 'rep':
                    out.append(Ins('nop'))
            out.append(b)
            prev = b
        return out


FLOW = re.compile(r'^(J|DO |REP|RTS|RTI|STOP|WAIT|DC )')


def decode_words(rng, n):
    """n random instruction words that don't change the flow (the disassembler says which)"""
    cand = []
    for _ in range(n * 4):
        k = rng.random()
        w = rng.getrandbits(20) if k < 0.6 else rng.getrandbits(24)
        cand.append((w, rng.choice([rng.randrange(0x200), rng.getrandbits(24)])))
    inp = ''.join('%06X %06X\n' % p for p in cand)
    r = subprocess.run([RUN, '--dis-stdin'], input=inp, capture_output=True, text=True)
    out = []
    for (w0, w1), line in zip(cand, r.stdout.splitlines()):
        text = line.split(' ', 1)[1]
        if FLOW.match(text) and not (text.startswith('DC ') and rng.random() < 0.3):
            continue
        out.append((w0, w1, text))
    return out[:n]


def make_case(rng, idx, cls=None, n=None):
    cls = cls or rng.choice(list(Gen.CLASSES))
    g = Gen(rng, 'mix' if cls == 'decode' else cls)
    org = ORG
    if cls == 'decode':
        code = []
        for w0, w1, text in decode_words(rng, rng.randrange(1, 3)):
            code += ['dc $%06X' % w0, 'dc $%06X' % w1]
        code += ['nop', 'nop']
        g.mem['p'] = [0] * 0x100                        # (the vectors: NOPs)
    else:
        code = g.program(n or (rng.randrange(1, 4) if cls in Gen.SHORT else rng.randrange(4, 14)))
    if cls == 'extp':
        org = rng.choice([0x200, 0x1000, 0x2345, 0x7F00, 0xC000])
    data = []
    for sp, base, words in (('x', 0, g.mem['x']), ('y', 0, g.mem['y']), ('p', 0, g.mem['p']),
                            ('y', 0xFFC0, g.mem['io'])):
        data.append('org %s:$%X' % (sp, base))
        for i in range(0, len(words), 8):
            data.append('dc ' + ','.join('$%06X' % w for w in words[i:i + 8]))
    data.append('org p:$%X' % org)
    regs = dict(g.regs)
    regs['bcr'] = 0
    if cls in ('waits', 'extp'):
        regs['bcr'] = rng.choice([0x1111, 0x2222, 0x0001, 0x0010, 0x0100, 0x1000, rng.getrandbits(16) & 0x3333])
    regs['ipr'] = 0
    c = {'name': '%s-%d' % (cls, idx), 'cls': cls, 'code': code, 'data': data, 'regs': regs, 'stack': g.stack}
    if org != ORG:
        c['org'] = org
    return c


# ---------------------------------------------------------------------------
# running
# ---------------------------------------------------------------------------

def oracle_case(c):
    return {'name': c['name'], 'source': '\n'.join(c['data'] + c['code']), 'regs': c['regs'],
            'stack': c['stack'], 'dump': [list(w) for w in WINDOWS], 'dump_stack': True,
            'max_cycles': c.get('max_cycles', 30000), 'org': c.get('org', ORG)}


def run_dsprun(c, res, trace=False, stop_illegal=False):
    """The oracle's binary through dsprun; its state as the oracle's names"""
    end = res['asm']['end']
    lines = []
    for sp, addr, words in res['asm']['image']:
        for i, w in enumerate(words):
            a = (addr + i) & 0xFFFF
            if sp == 'p' and a == end:
                w = STOP
            lines.append('%s %04X %06X' % (sp.upper(), a, w))
    with tempfile.NamedTemporaryFile('w', suffix='.out', delete=False) as f:
        f.write('\n'.join(lines) + '\n')
        prog = f.name
    regs = c['regs']
    args = [RUN, prog, '--max', '200000', '--dump-stack', '--pc', '%X' % c.get('org', ORG)]
    for k, v in regs.items():
        if k in ('bcr',):
            args += ['--bcr', '%X' % v]
            continue
        args += ['--set', '%s=%X' % (k.upper(), v)]
    for i, (hi, lo) in enumerate(c['stack'], 1):
        args += ['--stack', '%d=%X:%X' % (i, hi, lo)]
    for sp, a, n in WINDOWS:
        args += ['--dump', '%s:%X:%d' % (sp.upper(), a, n), '--changed', '%s:%X:%d' % (sp.upper(), a, n)]
    if trace:
        args.append('--trace')
    if stop_illegal:
        args.append('--stop-illegal')
    r = subprocess.run(args, capture_output=True, text=True)
    os.unlink(prog)
    if trace:
        sys.stderr.write(r.stderr)
    return json.loads(r.stdout)


def state_of_oracle(res):
    rg = res['regs']
    s = {}
    s['a'] = (rg['a2'] << 48) | (rg['a1'] << 24) | rg['a0']
    s['b'] = (rg['b2'] << 48) | (rg['b1'] << 24) | rg['b0']
    for k in DATA + tuple('%s%d' % (p, i) for p in 'rnm' for i in range(8)) + ('sr', 'omr', 'sp', 'la', 'lc'):
        s[k] = rg[k]
    s['pc'] = rg['pc']
    for i, (hi, lo) in enumerate(res['stack'], 1):
        s['ss%d' % i] = (hi, lo)
    for sp, start, vals in res['mem']:
        for i, v in enumerate(vals):
            s['%s:%04X' % (sp, (start + i) & 0xFFFF)] = v
    s['ipr'] = res['io'].get('ipr')
    s['bcr'] = res['io'].get('bcr')
    return s


def state_of_dsprun(d, end):
    s = {}
    s['a'] = int(d['A'], 16)
    s['b'] = int(d['B'], 16)
    for k in DATA + tuple('%s%d' % (p, i) for p in 'rnm' for i in range(8)) + ('sr', 'omr', 'sp', 'la', 'lc'):
        s[k] = int(d[k.upper()], 16)
    s['pc'] = (int(d['PC'], 16) - 1) & 0xFFFF if d['stopped'] else int(d['PC'], 16)
    for i, (hi, lo) in enumerate(d['stack'], 1):
        s['ss%d' % i] = (int(hi, 16), int(lo, 16))
    for k, v in d.items():
        if ':' in k:
            s['%s:%s' % (k[0].lower(), k[2:])] = int(v, 16)
    s['ipr'] = int(d['IPR'], 16)
    s['bcr'] = int(d['BCR'], 16)
    return s


def word_at(res, addr):
    for sp, a, words in res['asm']['image']:
        if sp == 'p' and a <= addr < a + len(words):
            return words[addr - a]
    return 0


SR_BITS = {0: 'C', 1: 'V', 2: 'Z', 3: 'N', 4: 'U', 5: 'E', 6: 'L', 7: 'b7', 8: 'I0', 9: 'I1', 10: 'S0', 11: 'S1',
           12: 'b12', 13: 'T', 14: 'b14', 15: 'LF'}


def compare(c, res, d):
    """Differences: (state list, clock difference or None, notes)"""
    end = res['asm']['end']
    so, sd = state_of_oracle(res), state_of_dsprun(d, end)
    diffs = []
    for k in so:
        if k in ('ipr', 'bcr') and so[k] is None:
            continue
        if so[k] != sd.get(k):
            diffs.append(k)
    notes = []
    if d.get('changed'):
        notes.append('dsprun wrote outside the windows: ' + ' '.join(d['changed'][:8]))
        if c.get('cls') != 'decode':
            diffs.append('outside')
    if d.get('illegal') and d.get('illegal_at', -1) >= 0:
        notes.append('dsprun ran %d illegal words, the first at P:$%X (%06X)' % (
            d['illegal'], d['illegal_at'], word_at(res, d['illegal_at'])))
        diffs.append('core-illegal')
    if not d.get('stopped') and not (d.get('illegal_at', -1) >= 0 and res.get('status') == 'stopped'):
        diffs.append('nostop')
    ocyc = res['regs'].get('cycles')
    dcyc = d['clk'] - (STOP_CLOCKS if d.get('stopped') else 0)
    clock = None
    if ocyc is not None and ocyc - OSC_FILL != dcyc:
        clock = (ocyc - OSC_FILL) - dcyc
    return diffs, clock, notes, so, sd


def signature(diffs, so, sd):
    """A coarse name for a set of differences"""
    parts = set()
    for k in diffs:
        if k in ('a', 'b'):
            parts.add('acc')
        elif k in DATA:
            parts.add('xy')
        elif k[0] in 'rnm' and k[1:].isdigit():
            parts.add(k[0] + 'n')
        elif k == 'sr':
            x = so['sr'] ^ sd['sr']
            parts.add('sr:' + '+'.join(SR_BITS[b] for b in range(16) if x >> b & 1))
        elif k.startswith('ss'):
            parts.add('stack')
        elif ':' in k:
            parts.add('mem' + k[0])
        else:
            parts.add(k)
    return ','.join(sorted(parts))


def words_and_text(res, org, upto):
    """The instructions from org to upto as (address, words, text), by the core's disassembler"""
    mem = {}
    for sp, a, words in res['asm']['image']:
        if sp == 'p':
            for i, w in enumerate(words):
                mem[(a + i) & 0xFFFF] = w
    out, a = [], org
    pairs = []
    for i in range(64):
        pairs.append((a, mem.get(a, 0), mem.get((a + 1) & 0xFFFF, 0)))
        a = (a + 1) & 0xFFFF
    r = subprocess.run([RUN, '--dis-stdin'], input=''.join('%06X %06X\n' % (w0, w1) for _, w0, w1 in pairs),
                       capture_output=True, text=True)
    lines = r.stdout.splitlines()
    a = org
    while a != upto and len(out) < 32:
        i = (a - org) & 0xFFFF
        if i >= len(lines):
            break
        n, text = lines[i].split(' ', 1)
        out.append((a, int(n), text))
        a = (a + int(n)) & 0xFFFF
    return out


LOGIC = ('AND', 'OR', 'EOR', 'NOT', 'LSL', 'LSR', 'ROL', 'ROR')


def duplicate_destination(text):
    """A parallel-move instruction whose ALU and move (or two moves) write the same register: 'NOT
    allowed' [FM A.7 MOVE]; SIM56000 halts after one ("Illegal Op-Code Encountered")"""
    t = text.split()
    if not t or t[0] in ('DC',) or t[0].startswith(('J', 'B', 'DO', 'REP', 'MOVEC', 'MOVEM', 'MOVEP', 'LUA',
                                                     'NORM', 'DIV', 'ORI', 'ANDI')):
        return False
    moves = t[1:] if t[0] == 'MOVE' else t[2:]
    seen = set()
    if t[0] not in ('MOVE', 'TST', 'CMP', 'CMPM') and len(t) > 1:
        dest = t[1].split(',')[-1].lower()
        if dest in ('a', 'b'):
            seen |= {dest} if t[0] not in LOGIC else {dest + '1', dest}
    for m in moves:
        if ',' not in m:
            continue
        dst = m.split(',')[-1].lower()
        if ':' in dst or dst.startswith('('):
            continue
        fam = {dst} | ({dst[0], dst[0] + '1'} if dst[0] in 'ab' and dst not in ('ab', 'ba') else set())
        if dst in ('a', 'b'):
            fam |= {dst + '0', dst + '1', dst + '2'}
        if dst in ('x', 'y', 'ab', 'ba', 'a10', 'b10'):
            fam = {'x0', 'x1'} if dst == 'x' else {'y0', 'y1'} if dst == 'y' else {'a', 'b'}
        if dst in ('a0', 'a2', 'b0', 'b2'):
            fam = {dst, dst[0]}
        if fam & seen:
            return True
        seen |= fam
    return False


def stopped(c, r, e):
    """SIM56000 stopped short of the end: it takes an undefined word's exception and halts at its vector
    P:$3E; it halts before some words and after a duplicate destination or a reserved ALU code
    ("Illegal Op-Code Encountered"). The core, stopped before its first illegal word: the same?"""
    d = run_dsprun(c, r, stop_illegal=True)
    spc = r['regs'].get('pc') or 0
    ia = d.get('illegal_at', -1)
    e.update(ocycles=r['regs'].get('cycles'), dclk=d['clk'], image=r['asm']['image'], end=r['asm']['end'],
             hazard=[], clock=None, diffs=[], detail={})
    org = c.get('org', ORG)
    if ia >= 0 and (ia == spc or spc in (0x3E, 0x3F)):
        rr = dict(r)
        rr['asm'] = dict(r['asm'], end=spc)
        diffs, clock, notes, so, sd = compare(c, rr, d)
        if spc in (0x3E, 0x3F):                         # (at the vector: the PC and the clocks differ)
            diffs = [k for k in diffs if k != 'pc']
            clock = None
        e.update(diffs=diffs, clock=clock, sig=signature(diffs, so, sd),
                 notes=notes + ['both take P:$%X (%06X) as illegal' % (ia, word_at(r, ia))],
                 detail={k: [fmt(so.get(k)), fmt(sd.get(k))] for k in diffs if k in so})
        e['kind'] = 'state' if diffs else 'clock' if clock else 'same'
        return e
    ins = words_and_text(r, org, spc)
    last = ins[-1] if ins else (spc, 1, '?')
    here = words_and_text(r, spc, (spc + 2) & 0xFFFF)[:1] or [(spc, 1, '?')]
    e['word'] = word_at(r, last[0])
    if ia == last[0]:
        e.update(kind='same', sig='', notes=['both refuse P:$%X %06X %s (the simulator after running it)' % (
            last[0], e['word'], last[2])])
    elif duplicate_destination(here[0][2]) or duplicate_destination(last[2]):
        a, t = (here[0][0], here[0][2]) if duplicate_destination(here[0][2]) else (last[0], last[2])
        e['word'] = word_at(r, a)
        e.update(kind='state', diffs=['dupdest'], sig='sim-halts: duplicate destination',
                 notes=['P:$%X %06X %s' % (a, e['word'], t)])
    elif ia >= 0:
        e.update(kind='state', diffs=['core-illegal'], sig='core-illegal', notes=[
            'the core refuses P:$%X (%06X %s); the simulator ran on to P:$%X' % (
                ia, word_at(r, ia), next((t for a, n, t in ins if a == ia), '?'), spc)])
        e['word'] = word_at(r, ia)
    else:
        e['word'] = word_at(r, spc)
        e.update(kind='state', diffs=['sim-illegal'], sig='sim-illegal', notes=[
            'the simulator halted before P:$%X %06X %s (after P:$%X %s); the core runs both' % (
                spc, e['word'], here[0][2], last[0], last[2])])
    return e


def run_batch(oracle, cases, jobs, verbose=True):
    """Oracle then dsprun; returns a list of result dicts"""
    ores = oracle.run_cases([oracle_case(c) for c in cases], jobs=jobs, verbose=verbose)
    out = [None] * len(cases)

    def one(i):
        c, r = cases[i], ores[i]
        e = {'case': c, 'status': r.get('status'), 'asm_errors': r.get('asm', {}).get('errors', []),
             'asm_warnings': r.get('asm', {}).get('warnings', [])}
        if r.get('status') == 'stopped':
            return stopped(c, r, e)
        if r.get('status') == 'timeout':
            # the simulator ran out of clocks, or stopped (it halts at some exceptions): the core too?
            d = run_dsprun(c, r)
            maxc = c.get('max_cycles', 30000)
            e['ocycles'], e['dclk'] = r['regs'].get('cycles'), d['clk']
            e['image'], e['end'] = r['asm']['image'], r['asm']['end']
            e['clock'] = None
            e['notes'] = ['simulator %s at P:$%X after %s clocks; core %s at P:$%s after %d clocks' % (
                r['status'], r['regs'].get('pc') or 0, r['regs'].get('cycles'),
                'stopped' if d['stopped'] else 'running', d['PC'], d['clk'])]
            if r['status'] == 'timeout' and (not d['stopped'] or d['clk'] >= maxc - 200):
                e['kind'], e['diffs'], e['sig'] = 'long', [], ''
            elif d.get('illegal'):                      # (the simulator ran a word the core took as illegal)
                e['kind'], e['diffs'], e['sig'] = 'state', ['core-illegal'], 'core-illegal'
                e['word'] = word_at(r, d['illegal_at'])
                e['hazard'] = []
            else:
                e['kind'], e['diffs'] = 'state', ['sim-' + r['status']]
                e['sig'] = 'sim-' + r['status']
                e['hazard'] = [x for x in e['asm_errors'] + e['asm_warnings']
                               if re.search(r'not available|pipeline', x, re.I)]
                if e['hazard']:
                    e['kind'] = 'pipeline'
            return e
        if r.get('status') != 'ok':
            e['kind'] = 'oracle-' + str(r.get('status'))
            e['error'] = r.get('error')
            return e
        d = run_dsprun(c, r)
        diffs, clock, notes, so, sd = compare(c, r, d)
        if 'core-illegal' in diffs:
            e['word'] = word_at(r, d['illegal_at'])
        e['diffs'] = diffs
        e['clock'] = clock
        e['notes'] = notes
        e['sig'] = signature(diffs, so, sd)
        e['detail'] = {k: [fmt(so.get(k)), fmt(sd.get(k))] for k in diffs if k in so}
        e['ocycles'] = r['regs'].get('cycles')
        e['dclk'] = d['clk']
        e['image'] = r['asm']['image']
        e['end'] = r['asm']['end']
        hazard = [x for x in e['asm_errors'] + e['asm_warnings'] if re.search(r'not available|pipeline', x, re.I)]
        e['hazard'] = hazard
        if hazard and (diffs or clock):
            e['kind'] = 'pipeline'
        elif diffs:
            e['kind'] = 'state'
        elif clock:
            e['kind'] = 'clock'
        else:
            e['kind'] = 'same'
        return e

    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as ex:
        for i, e in enumerate(ex.map(one, range(len(cases)))):
            out[i] = e
    return out


def fmt(v):
    if isinstance(v, tuple):
        return '%04X:%04X' % v
    if isinstance(v, int):
        return '%X' % v
    return v


# ---------------------------------------------------------------------------
# known differences: (name, test(entry) -> bool, explanation)
# ---------------------------------------------------------------------------

def end_exception(e):
    """The simulator stopped at an exception vector it was about to run when the program ended (the core
    takes an exception before the next instruction): interrupt latency, not modelled"""
    return e.get('sig') in ('sim-illegal', 'sim-stopped') and any('P:$%X ' % v in ' '.join(e.get('notes', []))
                                                                  for v in range(2, 0x3E))


def reserved_word(e):
    """A word the manual doesn't define (the core's disassembler: DC), refused by one of the two"""
    w = e.get('word')
    if w is None or not set(e.get('diffs', [])) & {'core-illegal', 'sim-illegal'}:
        return False
    r = subprocess.run([RUN, '--dis', '%06X' % w, '000000'], capture_output=True, text=True)
    return ' DC ' in ' ' + r.stdout


def executed(e):
    """A decode case's instructions (address, words, text) from its start to its end"""
    if e['case'].get('cls') != 'decode' or not e.get('image'):
        return []
    if '_ins' not in e:
        e['_ins'] = words_and_text({'asm': {'image': e['image']}}, e['case'].get('org', ORG), e['end'])
    return e['_ins']


AGU_DEST = re.compile(r',([RNM][0-7])\b')


def agu_pair_hazard(prev, nxt):
    """prev writes an AGU register (a move, LUA, Tcc, MOVEC, a bit operation) that nxt uses for an address
    or NORM's count: the next instruction sees the old value on the chip [UM 8.1.1 case 2], in SIM56000
    too; not modelled in the core"""
    w = set(AGU_DEST.findall(prev.upper()))
    t = nxt.upper()
    used = set(re.findall(r'\(R([0-7])', t))
    if t.startswith('NORM'):
        used |= set(re.findall(r'R([0-7])', t))
    return any(('%s%s' % (p, i)) in w for i in used for p in 'RNM')


def agu_hazard(e):
    ins = executed(e)
    return any(agu_pair_hazard(a[2], b[2]) for a, b in zip(ins, ins[1:]))


def runs_wait(e):
    return any(t.split()[0] in ('WAIT', 'STOP') for _, _, t in executed(e) if t.split())


def writes_omr(e):
    return any(re.search(r',OMR$', t.upper()) for _, _, t in executed(e))


def ext_high_byte(e):
    """A two-word decode instruction whose extension (an absolute address) has bits 23-16 set: SIM56000
    then charges no port A double access for it"""
    if not e.get('image'):
        return False
    res = {'asm': {'image': e['image']}}
    return any(n == 2 and word_at(res, (a + 1) & 0xFFFF) >> 16 for a, n, _ in executed(e))


def writes_sr(e):
    return any(re.search(r',SR$', t.upper()) for _, _, t in executed(e))


def macr_round_overflow(e):
    """Only V/L differ and a MACR ran: SIM56000 flags a rounding carry past bit 55 only when the product is
    >= 0 (500 random cases fit V = MAC overflow or (rounding overflow and product >= 0)); the manual's V is
    any overflow of the result, which the core follows"""
    return (e.get('kind') == 'state' and re.fullmatch(r'sr:(V|L|V\+L)', e.get('sig') or '') and
            any(re.match(r'\s*macr\b', l, re.I) for l in e['case']['code']))


def runs_duplicate(e):
    return e.get('kind') == 'state' and any(duplicate_destination(t) for _, _, t in executed(e))


KNOWN = [
    ('clock: program in external P: memory', lambda e: e['kind'] == 'clock' and e['case'].get('cls') == 'extp',
     'fetches on port A: an external X:/Y: access costs 2 more clocks in SIM56000 (contention with the '
     'fetch, not modelled); a two-word jump costs 6+3wp clocks taken or not (the core: 6+4wp taken, 6+2wp not, '
     'the tables\' formula)'),
    ('clock: SR written by a random word (exception timing)', lambda e: e['kind'] == 'clock' and writes_sr(e),
     'T set by a random word: the core runs the trace exception\'s vector before the run stops, the simulator '
     'later'),
    ('clock: absolute address with bits 23-16 set', lambda e: e['kind'] == 'clock' and ext_high_byte(e),
     'an extension word with junk in its high byte (no assembler makes one): SIM56000 charges no port A '
     'double access for it'),
    ('pipeline: AGU register used by the next instruction', agu_hazard,
     'an R, N or M register written and used for an address (or NORM\'s count) by the next instruction: '
     'the old value on the chip and in SIM56000 [UM 8.1.1 case 2], the new one in the core (not modelled)'),
    ('OMR written by a random word (the memory map changes)', writes_omr,
     'a new operating mode or DE: SIM56000 keeps fetching the program words loaded into internal P: RAM, the '
     'core fetches external memory (mode 3) or the bootstrap ROM (mode 1); its data map one instruction later'),
    ('sim-quirk: MACR rounding overflow after a negative product', macr_round_overflow,
     'MACR whose rounding carries past bit 55 when the product is negative: SIM56000 leaves V (and L) clear, '
     'the core sets them as the manual defines V (an overflow of the result)'),
    ('SR written by a random word (exception timing)', writes_sr,
     'a random MOVEC/bit operation into SR (T set, the mask lowered): the core takes the exception before '
     'the next word, the simulator a little later (interrupt latency, not modelled)'),
    ('WAIT/STOP executed (the run\'s end)', runs_wait,
     'SIM56000 stops when the prefetch reaches the end, the core waits for an interrupt'),
    ('reserved encoding', reserved_word,
     'a word with reserved bits or fields (DC in the core\'s disassembler): SIM56000 ignores some reserved '
     'bits (JMP xxx with bits 15-12 set, DO/REP and MOVEC/MOVEM\'s fixed bits, $0000xx) and runs the word, the '
     'core takes the illegal-instruction trap; or the other way round'),
    ('interrupt latency: exception at the end', end_exception,
     'an exception (stack error) raised by the last instructions: the core takes it at once, the simulator '
     'a few cycles later'),
    ('sim-halts: duplicate destination', lambda e: e.get('sig') == 'sim-halts: duplicate destination' or
     runs_duplicate(e),
     'a parallel move writing the register the ALU (or the other move) writes: "NOT allowed" [FM A.7], no '
     'result defined; SIM56000 halts after running one, the core runs it (the move wins)'),
]


def classify_known(e):
    for name, test, why in KNOWN:
        try:
            if test(e):
                return name
        except Exception:
            pass
    return None


# ---------------------------------------------------------------------------
# minimizing: drop lines while the difference stays
# ---------------------------------------------------------------------------

def deletable(line):
    s = line.strip()
    return s and not s.endswith(':') and not s.startswith(('org', 'dc'))


def same_kind(e, want):
    if e.get('kind') != want['kind']:
        return False
    if want['kind'] == 'state':
        return bool(set(e['diffs']) & set(want['diffs'])) and 'nostop' not in e['diffs']
    if want['kind'] == 'clock':
        return True
    return False


def minimize(oracle, entries, jobs, rounds=12, verbose=False):
    """Shrink each entry's program; returns the shrunk entries"""
    cur = list(entries)
    for rnd in range(rounds):
        batch, owners = [], []
        for idx, e in enumerate(cur):
            code = e['case']['code']
            for j, line in enumerate(code):
                if deletable(line):
                    c = dict(e['case'])
                    c['code'] = code[:j] + code[j + 1:]
                    c['name'] = e['case']['name'] + '-m'
                    batch.append(c)
                    owners.append(idx)
        if not batch:
            break
        res = run_batch(oracle, batch, jobs, verbose=verbose)
        changed = False
        best = {}
        for idx, r in zip(owners, res):
            if same_kind(r, cur[idx]):
                if idx not in best or len(r['case']['code']) < len(best[idx]['case']['code']):
                    best[idx] = r
        for idx, r in best.items():
            cur[idx] = r
            changed = True
        if not changed:
            break
    return cur


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

def find_oracle(path):
    path = path or os.environ.get('SIM56_ORACLE')
    if not path:
        return None, 'no oracle given (--oracle or SIM56_ORACLE)'
    if os.path.isdir(path):
        path = os.path.join(path, 'sim56.py')
    if not os.path.isfile(path):
        return None, 'no sim56.py at %s' % path
    spec = importlib.util.spec_from_file_location('sim56', path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    for need in (mod.DOSBOX, os.path.join(mod.TOOLS, 'SIM56000.EXE'), os.path.join(mod.TOOLS, 'ASM56000.EXE')):
        if not os.path.exists(need):
            return None, 'the oracle is missing %s' % need
    return mod, None


def describe(e, full=False):
    out = []
    c = e['case']
    out.append('  [%s] %s  %s' % (e['kind'], c['name'], e.get('sig', '')))
    for line in c['code']:
        out.append('      ' + line)
    for k, (o, d) in list(e.get('detail', {}).items())[:12]:
        out.append('    %-8s sim %-16s core %s' % (k, o, d))
    if e.get('clock'):
        out.append('    clocks: sim %s core %s (sim - core = %+d)' % (
            e['ocycles'] - OSC_FILL, e['ocycles'] - OSC_FILL - e['clock'], e['clock']))
    for n in e.get('notes', []):
        out.append('    ' + n)
    for h in e.get('hazard', [])[:3]:
        out.append('    asm: ' + h)
    if full:
        rg = c['regs']
        out.append('    start: ' + ' '.join('%s=%X' % (k, v) for k, v in rg.items()))
    return '\n'.join(out)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('-n', type=int, default=2000, help='cases (default 2000)')
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('-j', '--jobs', type=int, default=16, help='DOSBox workers (default 16)')
    ap.add_argument('--oracle', help='sim56.py or its folder (default $SIM56_ORACLE)')
    ap.add_argument('--class', dest='classes', help='program classes, comma-separated (%s)' %
                    ','.join(Gen.CLASSES))
    ap.add_argument('--length', type=int, help='items per program (default 4-13)')
    ap.add_argument('--minimize', type=int, default=3, help='examples to shrink per signature (default 3)')
    ap.add_argument('--out', help='write every differing case as JSON here')
    ap.add_argument('--replay', help='run the cases in a JSON file again (from --out)')
    ap.add_argument('--index', type=int, help='with --replay: only this one')
    ap.add_argument('--trace', action='store_true', help='with --replay: dsprun traces each instruction')
    ap.add_argument('--strict-clock', action='store_true', help='exit 1 for unexplained clock differences too')
    ap.add_argument('--quiet', action='store_true')
    a = ap.parse_args(argv)
    if not os.path.exists(RUN):
        print('diff_sim: build/dsprun missing (make -C %s)' % HERE)
        return 2
    oracle, why = find_oracle(a.oracle)
    if not oracle:
        print('diff_sim: skipped: %s' % why)
        return 0
    if a.replay:
        saved = json.load(open(a.replay))
        cases = [e['case'] if 'case' in e else e for e in saved]
        if a.index is not None:
            cases = [cases[a.index]]
        res = run_batch(oracle, cases, a.jobs, verbose=not a.quiet)
        for e in res:
            print(describe(e, full=True))
            if a.trace and e.get('image'):
                ores = {'asm': {'end': e['end'], 'image': e['image']}}
                run_dsprun(e['case'], ores, trace=True)
        return 0
    rng = random.Random(a.seed)
    classes = a.classes.split(',') if a.classes else None
    cases = []
    for i in range(a.n):
        cls = rng.choice(classes) if classes else None
        cases.append(make_case(rng, i, cls, a.length))
    res = run_batch(oracle, cases, a.jobs, verbose=not a.quiet)
    kinds = collections.Counter(e['kind'] for e in res)
    print('diff_sim: %d cases (seed %d): %s' % (len(res), a.seed, ', '.join(
        '%s %d' % kv for kv in sorted(kinds.items()))))
    bad_asm = [e for e in res if e['kind'] == 'oracle-asm_error']
    if bad_asm and not a.quiet:
        errs = collections.Counter(re.sub(r'line \d+: ', '', x) for e in bad_asm for x in e['asm_errors'])
        print('assembler errors (cases not run):')
        for msg, n in errs.most_common(8):
            print('  %5d  %s' % (n, msg))
    groups = collections.defaultdict(list)
    for e in res:
        if e['kind'] in ('state', 'clock', 'pipeline'):
            known = classify_known(e)
            key = (e['kind'], known or (e.get('sig') or '') if e['kind'] != 'clock' else known or 'clock', bool(known))
            groups[key].append(e)
    why = {name: text for name, _, text in KNOWN}
    unexplained = unexplained_clock = 0
    to_min = []
    order = sorted(groups.items(), key=lambda kv: (kv[0][2], kv[0][0], -len(kv[1])))
    for (kind, sig, known), es in order:
        es.sort(key=lambda e: len(e['case']['code']))
        if kind == 'pipeline' or known:
            continue
        if kind == 'state':
            unexplained += len(es)
        else:
            unexplained_clock += len(es)
        to_min += es[:a.minimize]
    shrunk = {}
    if to_min and a.minimize:
        for e in minimize(oracle, to_min, a.jobs, verbose=False):
            shrunk[e['case']['name'].split('-m')[0]] = e
    for (kind, sig, known), es in order:
        label = 'known' if known else 'pipeline hazard (assembler)' if kind == 'pipeline' else 'UNEXPLAINED'
        print('\n== %s %s: %s (%d cases)' % (label, kind, sig, len(es)))
        if known:
            print('   ' + why[sig])
        for e in es[:1 if known or kind == 'pipeline' else max(1, a.minimize)]:
            m = shrunk.get(e['case']['name'])
            print(describe(m or e))
    if a.out:
        with open(a.out, 'w') as f:
            json.dump([{'case': e['case'], 'kind': e['kind'], 'sig': e.get('sig'), 'clock': e.get('clock'),
                        'known': classify_known(e), 'word': e.get('word')}
                       for e in res if e['kind'] not in ('same',)], f, indent=1)
    print('\ndiff_sim: %d state differences unexplained, %d clock differences unexplained' % (
        unexplained, unexplained_clock))
    return 1 if unexplained or (a.strict_clock and unexplained_clock) else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
