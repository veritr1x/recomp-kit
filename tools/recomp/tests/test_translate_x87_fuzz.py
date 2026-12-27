"""Random branchy x87 programs, translated with and without the x87 speedups
that start off ([translate.speedups] x87_carry and x87_st0_leaves), and run
against Unicorn.

    .venv/bin/python -m pytest -q tools/recomp/tests/test_translate_x87_fuzz.py
    RECOMP_X87_FUZZ=400 .venv/bin/python -m pytest -q ...   # a longer sweep
    RECOMP_X87_FUZZ_SEEDS=7,93 .venv/bin/python -m pytest -q ...   # chosen programs

test_x87_carry.py checks the cache with x87_carry against the
per-instruction helpers in a C interpreter; this file checks both against a
real x87 (Unicorn). Each program is hand-encoded machine code: straight x87
runs, forward branches on FCOMI/FUCOMI flags, on FNSTSW condition codes and
on memory bits (joins of equal and of different stack depths), counted loops
carrying an accumulator, calls to a plain x87 callee (a boundary), and calls
to an MSVC-style _ftol2 leaf, sometimes under another rounding mode. The
leaf is encoded here from the CRT's published algorithm (ftol2.asm). Each
program is translated three ways, all against the same Unicorn run:

- "default": the default switches (the cache writes the stack back at every label,
  the leaf is CALLed and runs translated);
- "carry": x87_carry on;
- "carry_leaves": x87_carry and x87_st0_leaves on, the leaf named in ST0_LEAVES so
  its call sites run runtime/x87_leaves.h's recipe instead.

Compared: the integer registers, the scratch page (every FST/FIST store, the
leaf's EDX:EAX and ECX) and an FNSAVE image at the end: control word, the
status word's condition codes, IE and TOP, the tag word, and every register
in use, bit for bit. Not compared, by design: the precision, underflow,
overflow, denormal and C1 status bits (the runtime does not model them), the
stack below ESP (the recipe does not write the return address and locals the
called leaf would), and EFLAGS at the final RET (dead there; the recipe
leaves the leaf's ADC/SBB flags unset, x87_leaves.h).

The values stay where a double and a real x87 with precision control at 53
bits agree exactly: no NaN or infinity is ever produced (divisors are
non-zero memory constants, square roots follow FABS), integers stay below
2^53, and the program sets precision control to double first."""
import os
import platform
import random
import shutil
import struct
import subprocess
import sys
import tempfile

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(ROOT, "tools/recomp"))
sys.path.insert(0, HERE)
import translate as T  # noqa: E402
import ctypes as C  # noqa: E402
from test_translate_insns import (  # noqa: E402
    EFLAGS_MISC_INIT, FPU_CW_INIT, FPU_TAG_INIT, REG_NAMES, SCRATCH, SCRATCH_SIZE, STACK_BASE,
    STACK_SIZE, ESP_INIT, MAGIC_RET, X86, Case, Emu, Native, NoImage, Opts, rand_regs, run_once)
from test_translate_flags_fuzz import Asm, Bytes, decode  # noqa: E402

SEEDS = ([int(x) for x in os.environ["RECOMP_X87_FUZZ_SEEDS"].split(",")]
         if os.environ.get("RECOMP_X87_FUZZ_SEEDS")
         else list(range(int(os.environ.get("RECOMP_X87_FUZZ", "60")))))
PROGRAMS = len(SEEDS)
RUNS = int(os.environ.get("RECOMP_X87_FUZZ_RUNS", "4"))
STRIDE = 0x1000
ARENA = 0x02000000           # above the insns and flags-fuzz arenas
OUT = SCRATCH + 0x100        # EDI: stores at [EDI+d], d < 0x100
SAVE = OUT + 0x100           # FNSAVE image (108 bytes)
DATA = SCRATCH + 0x400       # ESI: the constants below
MAX_DEPTH = 6

# [ESI+...] layout.
F32 = 0x00      # 16 floats
F64 = 0x40      # 8 doubles
I32 = 0x80      # 8 int32
I64 = 0xA0      # 8 int64
CW = 0xE0       # 4 control words: precision 53 bits, RC 0..3
BITS = 0xF0     # 16 random bytes for integer branches
# [EDI+...]: stores below RELOAD; doubles stored at RELOAD.. are loaded back.
RELOAD = 0xC0

SWITCHES = ("x87_carry", "x87_st0_leaves")
CONFIGS = {
    "default": {"x87_carry": False, "x87_st0_leaves": False},
    "carry": {"x87_carry": True, "x87_st0_leaves": False},
    "carry_leaves": {"x87_carry": True, "x87_st0_leaves": True},
}
ORDER = ("default", "carry", "carry_leaves")
# Status bits compared with Unicorn: C0, C2, C3 and TOP. Not IE: Unicorn
# (QEMU's older x87 helpers) does not raise it for an invalid FIST, so the
# runtime's IE is compared between the configurations instead.
SW_COMPARED = 0x0100 | 0x0400 | 0x4000 | 0x3800


def data_bytes(rng):
    nice = [0.25, 0.5, 0.75, 1.0, 1.5, 2.0, 3.0, 6.0, 0.125, 10.0, 2.5, 1.25]
    f32 = [rng.choice(nice) * rng.choice([1, -1]) for _ in range(16)]
    # Values with fractions that round differently per mode, for the leaf.
    f64 = [rng.choice([2.5, -2.5, 3.7, -3.7, 0.5, -0.5, 1e9 + 0.5, -1e9 - 0.75, 4294967296.5,
                       -0.0, 7.0, 123456.875, -2147483648.25, 3e15 + 0.5]) for _ in range(8)]
    i32 = [rng.randrange(-100000, 100000) for _ in range(8)]
    i64 = [rng.randrange(-2 ** 40, 2 ** 40) for _ in range(8)]
    cws = [0x027F | rc << 10 for rc in range(4)]
    return (struct.pack("<16f", *f32) + struct.pack("<8d", *f64) + struct.pack("<8i", *i32)
            + struct.pack("<8q", *i64) + struct.pack("<4H", *cws) + bytes(8)
            + bytes(rng.getrandbits(8) for _ in range(16)))


def mem(op, reg, disp):
    """ModRM with a disp32: [ESI+disp] (reg field `op`) or [EDI+disp]."""
    return bytes([0x80 | op << 3 | {"ESI": 6, "EDI": 7}[reg]]) + struct.pack("<i", disp)


class Gen(object):
    """One random program. The stack depth is tracked as an interval
    [lo, hi] over all paths that reach the current point, so every
    instruction is valid however it was reached."""

    def __init__(self, rng, a, names):
        self.rng, self.a, self.names = rng, a, names
        self.lo = self.hi = 0
        self.n = 0

    def label(self):
        self.n += 1
        return "%s_%d" % (self.names["main"], self.n)

    def out(self):
        """A store slot below RELOAD."""
        return 4 * self.rng.randrange(0, RELOAD // 4)

    def reload_slot(self):
        """A double slot that only FST/FSTP m64 write (zero until then)."""
        return RELOAD + 8 * self.rng.randrange(8)

    # ---- single instructions -------------------------------------------
    def push(self):
        rng, a = self.rng, self.a
        k = rng.randrange(6)
        if k == 0:
            a.data(b"\xd9" + mem(0, "ESI", F32 + 4 * rng.randrange(16)))      # FLD m32
        elif k == 1:
            a.data(b"\xdd" + mem(0, "ESI", F64 + 8 * rng.randrange(8)))       # FLD m64
        elif k == 2:
            a.data(b"\xdb" + mem(0, "ESI", I32 + 4 * rng.randrange(8)))       # FILD m32
        elif k == 3:
            a.data(b"\xdf" + mem(5, "ESI", I64 + 8 * rng.randrange(8)))       # FILD m64
        elif k == 4 and self.lo >= 1:
            a.raw(0xD9, 0xC0 + rng.randrange(self.lo))                         # FLD ST(i)
        elif k == 5 and rng.random() < 0.5:
            a.data(b"\xdd" + mem(0, "EDI", self.reload_slot()))                # FLD m64 stored earlier
        else:
            a.raw(0xD9, rng.choice([0xE8, 0xEE]))                              # FLD1 / FLDZ
        self.lo += 1
        self.hi += 1

    def pop(self):
        rng, a = self.rng, self.a
        k = rng.randrange(6)
        if k == 0:
            a.data(b"\xd9" + mem(3, "EDI", self.out()))                       # FSTP m32
        elif k == 1:
            a.data(b"\xdd" + mem(3, "EDI", self.reload_slot()))                  # FSTP m64
        elif k == 2 and self.lo >= 2:
            # FADDP/FSUBRP/FSUBP (no register products: a real x87's wider
            # exponent would not overflow where a double does)
            a.raw(0xDE, rng.choice([0xC0, 0xE0, 0xE8]) + rng.randrange(1, self.lo))
        elif k == 3:
            a.data(rng.choice([b"\xdb" + mem(3, "EDI", self.out()),          # FISTP m32
                               b"\xdf" + mem(7, "EDI", self.out() & ~7)]))   # FISTP m64
        elif k == 4:
            a.data(b"\xd8" + mem(3, "ESI", F32 + 4 * rng.randrange(16)))      # FCOMP m32
        else:
            a.raw(0xDD, 0xD8 + rng.randrange(self.lo))                         # FSTP ST(i)
        self.lo -= 1
        self.hi -= 1

    def neutral(self):
        rng, a = self.rng, self.a
        k = rng.randrange(10)
        if k == 0:
            op = rng.choice([0, 1, 4, 5, 6])                                   # FADD FMUL FSUB FSUBR FDIV
            a.data(b"\xd8" + mem(op, "ESI", F32 + 4 * rng.randrange(16)))
        elif k == 1:
            op = rng.choice([0, 1, 4, 5])                                      # (F64 holds -0.0: no FDIV)
            a.data(b"\xdc" + mem(op, "ESI", F64 + 8 * rng.randrange(8)))
        elif k == 2:
            i = rng.randrange(self.lo)
            # FADD/FSUB/FSUBR ST0,ST(i) or ST(i),ST0
            a.raw(rng.choice([0xD8, 0xDC]), rng.choice([0xC0, 0xE0, 0xE8]) + i)
        elif k == 3 and self.lo >= 2:
            a.raw(0xD9, 0xC8 + rng.randrange(1, self.lo))                      # FXCH ST(i)
        elif k == 4:
            a.raw(0xD9, rng.choice([0xE0, 0xE1]))                              # FCHS / FABS
        elif k == 5:
            a.data(rng.choice([b"\xd9" + mem(2, "EDI", self.out()),          # FST m32
                               b"\xdd" + mem(2, "EDI", self.reload_slot())]))   # FST m64
        elif k == 6:
            a.raw(0xDD, 0xD0 + rng.randrange(self.lo))                         # FST ST(i)
        elif k == 7:
            # FIST m32 (not m16: Unicorn's FIST m16 stores the indefinite
            # without raising IE, where an x87 and the runtime raise it)
            a.data(b"\xdb" + mem(2, "EDI", self.out()))
        elif k == 8:
            a.raw(0xD9, 0xE1, 0xD9, 0xFA)                                      # FABS; FSQRT
        else:
            a.data(b"\x8b" + mem(0, "ESI", I32 + 4 * rng.randrange(8)))       # MOV EAX,[ESI+d]
            a.data(b"\x89" + mem(0, "EDI", self.out()))                       # MOV [EDI+d],EAX

    def call_leaf(self, keep_ecx=True):
        """CALL _ftol2 (ST(0) to EDX:EAX, popped); keep what it returned.
        Under another rounding mode ECX (the remainder's float bits) is not
        kept: the runtime rounds x87 arithmetic to nearest whatever RC says
        (x86.h x87_set_cw), so the leaf's FSUBP of v and its integer may
        differ from an x87 in the sign of a zero remainder. EDX:EAX does not
        depend on that sign."""
        self.a.call(self.names["ftol2"])
        self.a.data(b"\x89" + mem(0, "EDI", self.out()))                      # EAX
        self.a.data(b"\x89" + mem(2, "EDI", self.out()))                      # EDX
        if keep_ecx:
            self.a.data(b"\x89" + mem(1, "EDI", self.out()))                  # ECX
        else:
            self.a.raw(0xB9, 0, 0, 0, 0)                                       # MOV ECX,0
        self.lo -= 1
        self.hi -= 1

    def op(self):
        r = self.rng.random()
        # Deep stacks too: real code carries 3-6 values across its branches.
        if self.lo == 0 or (r < 0.3 and self.hi < MAX_DEPTH) or (self.hi < 3 and r < 0.6):
            self.push()
        elif r < 0.5 and self.lo >= 1:
            self.pop()
        elif r < 0.57 and self.lo >= 1 and self.hi < 8:
            self.call_leaf()
        elif r < 0.62 and self.lo >= 1:
            self.a.call(self.names["helper"])
        else:
            self.neutral()

    def straight(self, n):
        for _ in range(n):
            self.op()

    def balanced(self, n, net):
        """Straight code whose net stack effect is `net`."""
        start = self.lo
        self.straight(n)
        while self.lo - start > net:
            self.pop()
        while self.lo - start < net:
            self.push()

    # ---- control flow ----------------------------------------------------
    def condition(self, cc_any):
        """Set flags and return the Jcc condition code to branch on."""
        rng, a = self.rng, self.a
        k = rng.randrange(3)
        if k == 0 and self.lo >= 2:
            i = rng.randrange(1, self.lo)
            op = rng.choice([(0xDB, 0xF0), (0xDB, 0xE8), (0xDF, 0xF0), (0xDF, 0xE8)])  # FCOMI FUCOMI FCOMIP FUCOMIP
            a.raw(op[0], op[1] + i)
            if op[0] == 0xDF:
                self.lo -= 1
                self.hi -= 1
            return rng.choice([2, 3, 4, 5, 6, 7, 10, 11])                      # JB JAE JE JNE JBE JA JP JNP
        if k == 1 and self.lo >= 1:
            a.data(b"\xd8" + mem(2, "ESI", F32 + 4 * rng.randrange(16)))      # FCOM m32
            a.raw(0xDF, 0xE0)                                                  # FNSTSW AX
            a.raw(0x25)                                                        # AND EAX,0x7d00
            a.data(struct.pack("<I", 0x7D00))                                  # (C0 C2 C3 and TOP; not C1/PE)
            if rng.random() < 0.3:
                a.raw(0x9E)                                                    # SAHF: CF=C0 PF=C2 ZF=C3
                return rng.choice([2, 3, 4, 5, 6, 7, 10, 11])
            a.raw(0xF6, 0xC4, rng.choice([0x01, 0x40, 0x41, 0x05, 0x44, 0x45])) # TEST AH,imm8
            return rng.choice([4, 5, 10, 11])                                  # JE JNE, and JP/JNP (test ah,5)
        a.raw(0xF6, 0x86)                                                      # TEST byte [ESI+d],imm8
        a.data(struct.pack("<iB", BITS + rng.randrange(16), 1 << rng.randrange(8)))
        return rng.choice([4, 5])

    def if_(self, equal):
        a = self.a
        cc = self.condition(True)
        skip = self.label()
        a.jcc(cc, skip)
        lo, hi = self.lo, self.hi
        self.balanced(self.rng.randrange(1, 5), 0 if equal else self.rng.choice([-1, 0, 1]))
        self.lo, self.hi = min(lo, self.lo), max(hi, self.hi)
        a.label(skip)
        self.clamp()

    def if_else(self, equal):
        a = self.a
        cc = self.condition(True)
        other, end = self.label(), self.label()
        a.jcc(cc, other)
        lo, hi = self.lo, self.hi
        net = 0 if equal else self.rng.choice([-1, 0, 1])
        self.balanced(self.rng.randrange(1, 5), net)
        a_lo, a_hi = self.lo, self.hi
        a.jmp(end)
        a.label(other)
        self.lo, self.hi = lo, hi
        self.balanced(self.rng.randrange(1, 5), 0 if equal else self.rng.choice([-1, 0, 1]))
        self.lo, self.hi = min(a_lo, self.lo), max(a_hi, self.hi)
        a.label(end)
        self.clamp()

    def clamp(self):
        """No path under- or overflows the stack."""
        assert 0 <= self.lo <= self.hi <= MAX_DEPTH + 1, (self.lo, self.hi)

    def loop(self):
        a = self.a
        if self.lo == 0:
            self.push()
        a.raw(0xBD)                                                            # MOV EBP,n
        a.data(struct.pack("<I", self.rng.randrange(1, 4)))
        head = self.label()
        a.label(head)
        start = (self.lo, self.hi)
        self.balanced(self.rng.randrange(1, 5), 0)
        if self.rng.random() < 0.5:
            self.if_(equal=True) if self.rng.random() < 0.5 else self.if_else(equal=True)
        # Every path round the loop leaves the depth it entered with.
        self.balanced(self.rng.randrange(0, 3), start[0] - self.lo)
        assert (self.lo, self.hi) == start
        a.raw(0x4D)                                                            # DEC EBP
        a.jcc(5, head)                                                         # JNZ head

    def rounding(self):
        """Another rounding mode for a few conversions, then back to RC 0."""
        a, rng = self.a, self.rng
        a.data(b"\xd9" + mem(5, "ESI", CW + 2 * rng.randrange(1, 4)))         # FLDCW
        for _ in range(rng.randrange(1, 3)):
            if self.lo == 0:
                self.push()
            if rng.random() < 0.6 and self.hi < 8:
                self.call_leaf(keep_ecx=False)
            else:
                a.data(rng.choice([b"\xdb" + mem(2, "EDI", self.out()),      # FIST m32
                                   b"\xd9" + mem(2, "EDI", self.out())]))    # FST m32
        a.data(b"\xd9" + mem(5, "ESI", CW))                                   # FLDCW (RC 0)

    def main(self):
        a = self.a
        a.label(self.names["main"])
        a.data(b"\xd9" + mem(5, "ESI", CW))                                   # FLDCW: 53 bits, RC 0
        for _ in range(self.rng.randrange(2, 6)):
            r = self.rng.random()
            if r < 0.3:
                self.straight(self.rng.randrange(1, 6))
            elif r < 0.5 and self.lo < MAX_DEPTH:
                self.if_(equal=self.hi >= MAX_DEPTH or self.lo == 0)
            elif r < 0.65 and self.lo < MAX_DEPTH:
                self.if_else(equal=self.hi >= MAX_DEPTH or self.lo == 0)
            elif r < 0.85:
                self.loop()
            else:
                self.rounding()
        a.raw(0xDD, 0xB7)                                                      # FNSAVE [EDI+0x100]
        a.data(struct.pack("<i", SAVE - OUT))
        a.raw(0xC3)


def helper(a, name):
    """A plain x87 callee: ST(0) *= a constant, ST(0) += ST(0)."""
    a.label(name)
    a.data(b"\xd8" + mem(1, "ESI", F32 + 4 * 3))                              # FMUL dword [ESI+0xc]
    a.raw(0xD8, 0xC0)                                                          # FADD ST0,ST0
    a.raw(0xC3)


def ftol2(a, name):
    """MSVC's _ftol2 as the CRT's ftol2.asm writes it: ST(0) to EDX:EAX
    toward zero, popped, the float remainder's adjusted bits left in ECX."""
    a.label(name)
    a.raw(0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x20, 0x83, 0xE4, 0xF0)               # PUSH EBP; MOV EBP,ESP; SUB ESP,0x20; AND ESP,-16
    a.raw(0xD9, 0xC0)                                                          # FLD ST(0)
    a.raw(0xD9, 0x54, 0x24, 0x18)                                              # FST dword [ESP+0x18]
    a.raw(0xDF, 0x7C, 0x24, 0x10)                                              # FISTP qword [ESP+0x10]
    a.raw(0xDF, 0x6C, 0x24, 0x10)                                              # FILD qword [ESP+0x10]
    a.raw(0x8B, 0x54, 0x24, 0x18)                                              # MOV EDX,[ESP+0x18]
    a.raw(0x8B, 0x44, 0x24, 0x10)                                              # MOV EAX,[ESP+0x10]
    a.raw(0x85, 0xC0)                                                          # TEST EAX,EAX
    a.jcc(4, name + "_qnan_or_zero")                                           # JE
    a.label(name + "_not_int")
    a.raw(0xDE, 0xE9)                                                          # FSUBP ST(1),ST
    a.raw(0x85, 0xD2)                                                          # TEST EDX,EDX
    a.jcc(9, name + "_positive")                                               # JNS
    a.raw(0xD9, 0x1C, 0x24)                                                    # FSTP dword [ESP]
    a.raw(0x8B, 0x0C, 0x24)                                                    # MOV ECX,[ESP]
    a.raw(0x81, 0xF1, 0x00, 0x00, 0x00, 0x80)                                  # XOR ECX,0x80000000
    a.raw(0x81, 0xC1, 0xFF, 0xFF, 0xFF, 0x7F)                                  # ADD ECX,0x7fffffff
    a.raw(0x83, 0xD0, 0x00)                                                    # ADC EAX,0
    a.raw(0x8B, 0x54, 0x24, 0x14)                                              # MOV EDX,[ESP+0x14]
    a.raw(0x83, 0xD2, 0x00)                                                    # ADC EDX,0
    a.jmp(name + "_exit")
    a.label(name + "_positive")
    a.raw(0xD9, 0x1C, 0x24)                                                    # FSTP dword [ESP]
    a.raw(0x8B, 0x0C, 0x24)                                                    # MOV ECX,[ESP]
    a.raw(0x81, 0xC1, 0xFF, 0xFF, 0xFF, 0x7F)                                  # ADD ECX,0x7fffffff
    a.raw(0x83, 0xD8, 0x00)                                                    # SBB EAX,0
    a.raw(0x8B, 0x54, 0x24, 0x14)                                              # MOV EDX,[ESP+0x14]
    a.raw(0x83, 0xDA, 0x00)                                                    # SBB EDX,0
    a.jmp(name + "_exit")
    a.label(name + "_qnan_or_zero")
    a.raw(0x8B, 0x54, 0x24, 0x14)                                              # MOV EDX,[ESP+0x14]
    a.raw(0xF7, 0xC2, 0xFF, 0xFF, 0xFF, 0x7F)                                  # TEST EDX,0x7fffffff
    a.jcc(5, name + "_not_int")                                                # JNE
    a.raw(0xD9, 0x5C, 0x24, 0x18)                                              # FSTP dword [ESP+0x18]
    a.raw(0xD9, 0x5C, 0x24, 0x18)                                              # FSTP dword [ESP+0x18]
    a.label(name + "_exit")
    a.raw(0xC9, 0xC3)                                                          # LEAVE; RET


def program(seed, base):
    """(code, [main, helper, ftol2] addresses) for one random program."""
    rng = random.Random(seed)
    names = {"main": "x%d_main" % seed, "helper": "x%d_helper" % seed, "ftol2": "x%d_ftol2" % seed}
    a = Asm()
    Gen(rng, a, names).main()
    helper(a, names["helper"])
    ftol2(a, names["ftol2"])
    labels = {}
    a.assemble(base, labels)
    code = a.emit(base, labels)
    return code, [labels[names[k]] for k in ("main", "helper", "ftol2")]


STATS = {}


def translate_program(code, base, addrs, config):
    saved_s, saved_l = dict(T.SPEEDUPS), dict(T.ST0_LEAVES)
    T.SPEEDUPS.update(CONFIGS[config])
    T.ST0_LEAVES[addrs[2]] = "ftol2"
    try:
        tr = T.Translator(Bytes(code, base), set(addrs), Opts())
        fns = []
        bounds = list(addrs) + [base + len(code)]
        for k, addr in enumerate(addrs):
            fn = T.Function(addr, "f_%08x" % addr, bounds[k + 1] - addr,
                            T.parse_listing_text(decode(code, base, addr, bounds[k + 1])))
            fn.measure(NoImage())
            tr.prepare(fn)
            fns.append(fn)
        tr.plan_flags(fns)       # as the driver does (flags die at the final RET)
        text = "\n".join("\n".join(tr.translate(fn)) for fn in fns)
        for key in ("_x87_carry_labels", "_x87_st0_leaf"):
            STATS[(config, key)] = STATS.get((config, key), 0) + tr.stats.get(key, 0)
        return text
    finally:
        T.SPEEDUPS.clear()
        T.SPEEDUPS.update(saved_s)
        T.ST0_LEAVES.clear()
        T.ST0_LEAVES.update(saved_l)


@pytest.fixture(scope="module")
def built():
    clang = shutil.which("clang")
    if clang is None:
        pytest.skip("clang is not on PATH")
    if platform.system() == "Windows":
        pytest.skip("the instruction harness builds as a POSIX shared library")
    progs, parts, addrs_all = [], ['#include "x86.h"', '#include "x87_leaves.h"',
                                   "#define CALL_FN(a) fn_##a(c)",
                                   "#define TAIL_FN(a) fn_##a(c)", ""], []
    for k, config in enumerate(ORDER):
        for j, seed in enumerate(SEEDS):
            base = ARENA + (k * PROGRAMS + j) * STRIDE
            code, addrs = program(seed, base)
            assert len(code) <= STRIDE, "program %d is %d bytes" % (seed, len(code))
            progs.append((config, seed, base, code, addrs))
            addrs_all += addrs
    parts += ["void fn_%08x(X86 *c);" % a for a in addrs_all]
    for config, seed, base, code, addrs in progs:
        parts.append("/* program %d, %s */\n%s\n" % (seed, config, translate_program(code, base, addrs, config)))
    work = tempfile.mkdtemp(prefix="translate-x87-fuzz-")
    end = ARENA + len(ORDER) * PROGRAMS * STRIDE
    with open(os.path.join(work, "synth.c"), "w") as fh:
        fh.write("\n".join(parts))
    with open(os.path.join(work, "table.c"), "w") as fh:
        fh.write('#include "x86.h"\n')
        fh.write("".join("void fn_%08x(X86 *c);\n" % a for a in addrs_all))
        fh.write("int recomp_is_call_return(uint32_t t) { return t == 0x%08xu || "
                 "(t >= 0x%08xu && t < 0x%08xu); }\n" % (MAGIC_RET, ARENA, end))
        fh.write("int32_t recomp_index_of(uint32_t t) { switch (t) {\n")
        fh.write("".join("case 0x%08xu: return %d;\n" % (a, k) for k, a in enumerate(addrs_all)))
        fh.write("default: return -1; } }\n")
        fh.write("void recomp_call(X86 *c, uint32_t t) { switch (t) {\n")
        fh.write("".join("case 0x%08xu: fn_%08x(c); return;\n" % (a, a) for a in addrs_all))
        fh.write("default: recomp_unknown_call(c, t); } }\n")
        fh.write("void recomp_jump(X86 *c, uint32_t t) { if (t == 0x%08xu) { c->eip = t; return; } "
                 "recomp_call(c, t); }\n" % MAGIC_RET)
    lib = os.path.join(work, "libx87fuzz" + (".dylib" if platform.system() == "Darwin" else ".so"))
    subprocess.check_call([clang, "-O1", "-std=c11", "-w", "-fPIC", "-shared",
                           "-I", os.path.join(ROOT, "runtime"), os.path.join(HERE, "harness.c"),
                           os.path.join(work, "synth.c"), os.path.join(work, "table.c"), "-o", lib])
    return Native(lib), progs


class FuzzEmu(Emu):
    def __init__(self):
        Emu.__init__(self)
        self.u.mem_map(ARENA, len(ORDER) * PROGRAMS * STRIDE)


def check_save(native, emu):
    """The FNSAVE image: CW, the compared SW bits, the tag word, and each
    register in use."""
    n, u = native[SAVE:SAVE + 108], emu[SAVE:SAVE + 108]
    cw = [struct.unpack("<H", x[0:2])[0] for x in (n, u)]
    sw = [struct.unpack("<H", x[4:6])[0] & SW_COMPARED for x in (n, u)]
    tag = [struct.unpack("<H", x[8:10])[0] for x in (n, u)]
    assert cw[0] == cw[1], "FNSAVE control word: native %04x unicorn %04x" % tuple(cw)
    assert sw[0] == sw[1], "FNSAVE status word: native %04x unicorn %04x" % tuple(sw)
    assert tag[0] == tag[1], "FNSAVE tag word: native %04x unicorn %04x" % tuple(tag)
    top = (sw[1] >> 11) & 7
    for i in range(8):
        if (tag[1] >> (2 * ((top + i) & 7))) & 3 == 3:
            continue
        a, b = n[28 + 10 * i:38 + 10 * i], u[28 + 10 * i:38 + 10 * i]
        assert a == b, "FNSAVE ST(%d): native %s unicorn %s" % (i, a.hex(), b.hex())


@pytest.mark.parametrize("config", ORDER)
def test_random_x87_programs_match_unicorn(built, config):
    native, progs = built
    emu = FuzzEmu()
    failures = []
    for cfg, seed, base, code, addrs in progs:
        if cfg != config:
            continue
        case = Case("x87 program %d" % seed, addrs[0], [], code.hex(),
                    ignore=((STACK_BASE, ESP_INIT - STACK_BASE), (SAVE, 108)), check=check_save)
        rng = random.Random(seed * 7919)
        for _ in range(RUNS):
            case.setup = lambda r: {"regs": {"ESI": DATA, "EDI": OUT, "EBP": 0},
                                    "mem": [(DATA, data_bytes(r))]}
            try:
                run_once(case, native, emu, rng, flags=False)
            except AssertionError as e:
                failures.append("program %d (%s): %s" % (seed, config, str(e).splitlines()[0]))
                break
    assert not failures, "%d of %d programs differ under %s:\n%s" % (
        len(failures), PROGRAMS, config, "\n".join(failures[:10]))


def native_run(native, addr, seed):
    """One run of the translated code alone: (registers, scratch page)."""
    rng = random.Random(seed)
    data = data_bytes(rng)
    regs = dict(rand_regs(rng), ESI=DATA, EDI=OUT, EBP=0)
    native.zero(STACK_BASE, STACK_SIZE)
    native.zero(SCRATCH, SCRATCH_SIZE)
    native.write(DATA, data)
    native.write(ESP_INIT, struct.pack("<I", MAGIC_RET))
    c = X86()
    for i, name in enumerate(REG_NAMES):
        c.r[i] = ESP_INIT if name == "ESP" else regs[name]
    c.eflags_misc, c.fpu_cw, c.fpu_tag = EFLAGS_MISC_INIT, FPU_CW_INIT, FPU_TAG_INIT
    native.lib.harness_run(addr, C.byref(c))
    return list(c.r), native.read(SCRATCH, SCRATCH_SIZE)


@pytest.mark.parametrize("config", ORDER[1:])
def test_the_speedups_leave_what_the_default_leaves(built, config):
    """Against the default translation of the same program, natively: every
    register, every store and the whole FNSAVE image but for the values of
    empty registers (the trimmed write-back does not store them), including
    the status bits Unicorn does not model (IE from an invalid conversion)."""
    native, progs = built
    by = {(cfg, seed): addrs for cfg, seed, base, code, addrs in progs}
    failures = []
    for seed in SEEDS:
        for run in range(RUNS):
            got, want = (native_run(native, by[(cfg, seed)][0], seed * 31 + run) for cfg in (config, "default"))
            if got[0] != want[0]:
                failures.append("program %d: registers %s" % (seed, [
                    (REG_NAMES[i], "%08x" % a, "%08x" % b) for i, (a, b) in enumerate(zip(got[0], want[0])) if a != b]))
                break
            g, w = bytearray(got[1]), bytearray(want[1])
            off = SAVE - SCRATCH
            sw = struct.unpack("<H", w[off + 4:off + 6])[0]
            tag = struct.unpack("<H", w[off + 8:off + 10])[0]
            for i in range(8):
                if (tag >> (2 * (((sw >> 11) + i) & 7))) & 3 == 3:
                    g[off + 28 + 10 * i:off + 38 + 10 * i] = w[off + 28 + 10 * i:off + 38 + 10 * i]
            if g != w:
                k = next(k for k in range(len(g)) if g[k] != w[k])
                failures.append("program %d: scratch at %08x: %02x, default %02x" % (seed, SCRATCH + k, g[k], w[k]))
                break
    assert not failures, "%d of %d programs differ from the default under %s:\n%s" % (
        len(failures), PROGRAMS, config, "\n".join(failures[:10]))


def test_the_programs_exercise_the_speedups(built):
    """The comparison means something only if labels keep the stack and the
    leaf's call sites take the recipe."""
    assert STATS.get(("carry", "_x87_carry_labels"), 0) >= PROGRAMS
    assert STATS.get(("carry_leaves", "_x87_carry_labels"), 0) >= PROGRAMS
    assert STATS.get(("carry_leaves", "_x87_st0_leaf"), 0) >= PROGRAMS // 2
    assert STATS.get(("default", "_x87_st0_leaf"), 0) == 0
    assert STATS.get(("default", "_x87_carry_labels"), 0) == 0
