"""Random branchy programs, translated and run against Unicorn.

    .venv/bin/python -m pytest -q tools/recomp/tests/test_translate_flags_fuzz.py
    RECOMP_FLAG_FUZZ=2000 .venv/bin/python -m pytest -q ...   # a longer sweep

Flag liveness decides which flags the emitter stores; a mistake shows up as a
branch, SETcc, CMOVcc, ADC/SBB, PUSHFD or callee reading a flag nobody
stored. Each program here is a handful of functions built from flag-heavy
instructions joined by forward conditional branches, counted loops, direct
calls and calls through a register, with callees that read flags on entry and
shifts whose count may be zero (which must leave every flag alone). The
machine code is decoded by the production decoder, translated with the
whole-program flag plan exactly as the driver does, compiled with harness.c, and run beside
Unicorn from the same registers and memory: registers, the stack and the
scratch page must agree, and the defined flags at the final RET too where no
flag plan ends them there (translate.py plan_flags: flags die at a RET no
caller reads).

Only flags x86 defines are ever observed: no MUL, BT or multi-bit shifts
(their OF/SF/AF are undefined) and PUSHFD's AF bit is masked off before use.
"""
import ctypes as C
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
from test_translate_insns import (  # noqa: E402
    CODE_BASE, CODE_SIZE, SCRATCH, ESP_INIT, MAGIC_RET, Case, Emu, Native, NoImage, Opts,
    run_once)

# RECOMP_FLAG_FUZZ_SEEDS=139,1094 reruns chosen programs of a longer sweep.
SEEDS = ([int(x) for x in os.environ["RECOMP_FLAG_FUZZ_SEEDS"].split(",")]
         if os.environ.get("RECOMP_FLAG_FUZZ_SEEDS")
         else list(range(int(os.environ.get("RECOMP_FLAG_FUZZ", "48")))))
PROGRAMS = len(SEEDS)
RUNS = int(os.environ.get("RECOMP_FLAG_FUZZ_RUNS", "6"))
STRIDE = 0x800                 # bytes per program in the code arena
FUNCS = 4                      # functions per program
DATA = SCRATCH + 0x100         # ESI points here; [ESI+d] stays in scratch
SCRATCH_REGS = [0, 1, 2, 3, 7]  # EAX ECX EDX EBX EDI (EBP counts loops, ESI is the data pointer)
CC = list(range(16))


class Asm(object):
    """Just enough of an assembler: raw bytes, labels, rel32 branches."""

    def __init__(self):
        self.items = []

    def raw(self, *bs):
        self.items.append(("raw", bytes(bs)))

    def data(self, b):
        self.items.append(("raw", b))

    def label(self, name):
        self.items.append(("label", name))

    def jcc(self, cc, name):
        self.items.append(("jcc", cc, name))

    def jmp(self, name):
        self.items.append(("jmp", name))

    def call(self, name):
        self.items.append(("call", name))

    def assemble(self, base, labels):
        size = {"raw": None, "label": 0, "jcc": 6, "jmp": 5, "call": 5, "movedi": 5}
        pc, here = base, {}
        for it in self.items:
            if it[0] == "label":
                here[it[1]] = pc
            pc += len(it[1]) if it[0] == "raw" else size[it[0]]
        labels.update(here)
        return here

    def emit(self, base, labels):
        out, pc = bytearray(), base
        for it in self.items:
            if it[0] == "raw":
                out += it[1]
            elif it[0] == "jcc":
                out += bytes([0x0F, 0x80 | it[1]]) + struct.pack("<i", labels[it[2]] - (pc + 6))
            elif it[0] == "jmp":
                out += b"\xe9" + struct.pack("<i", labels[it[1]] - (pc + 5))
            elif it[0] == "call":
                out += b"\xe8" + struct.pack("<i", labels[it[1]] - (pc + 5))
            elif it[0] == "movedi":
                out += b"\xbf" + struct.pack("<I", labels[it[1]])
            pc = base + len(out)
        return bytes(out)


def flag_reader(rng, a):
    """An instruction whose result depends on some flags."""
    r, s = rng.choice(SCRATCH_REGS), rng.choice(SCRATCH_REGS)
    k = rng.randrange(6)
    if k == 0:
        a.raw(0x0F, 0x90 | rng.choice(CC), 0xC0 | rng.randrange(8))           # SETcc r8
    elif k == 1:
        a.raw(0x0F, 0x40 | rng.choice(CC), 0xC0 | r << 3 | s)                  # CMOVcc r, s
    elif k == 2:
        a.raw(rng.choice([0x11, 0x19]), 0xC0 | s << 3 | r)                     # ADC/SBB r, s
    elif k == 3:
        a.raw(0x83, 0xC0 | rng.choice([2, 3]) << 3 | r, rng.randrange(256))    # ADC/SBB r, imm8
    elif k == 4:
        a.raw(0x9C, 0x58 | r)                                                  # PUSHFD; POP r
        a.raw(0x81, 0xE0 | r)                                                  # AND r, ~AF
        a.data(struct.pack("<I", 0xFFFFFFEF))
        a.raw(0x50 | r, 0x58 | r)                                              # PUSH r; POP r: mask the stack copy too
    else:
        a.raw(0xD1, 0xC0 | rng.choice([2, 3]) << 3 | r)                        # RCL/RCR r, 1


def flag_writer(rng, a):
    r, s = rng.choice(SCRATCH_REGS), rng.choice(SCRATCH_REGS)
    k = rng.randrange(13)
    if k == 0:
        a.raw(rng.choice([0x01, 0x09, 0x21, 0x29, 0x31, 0x39, 0x85]), 0xC0 | s << 3 | r)
    elif k == 1:
        a.raw(0x83, 0xC0 | rng.choice([0, 1, 4, 5, 6, 7]) << 3 | r,
              rng.choice([0, 1, 0x7F, 0x80, 0xFF, rng.randrange(256)]))
    elif k == 2:
        a.raw(rng.choice([0x00, 0x28, 0x38, 0x30, 0x20, 0x84]), 0xC0 | rng.randrange(8) << 3 | rng.randrange(8))
    elif k == 3:
        a.raw(rng.choice([0x40, 0x48]) | r)                                    # INC/DEC r
    elif k == 4:
        a.raw(0xF7, 0xC0 | rng.choice([2, 3]) << 3 | r)                        # NOT/NEG r
    elif k == 5:
        a.raw(0xD1, 0xC0 | rng.choice([0, 1, 4, 5, 7]) << 3 | r)               # shift/rotate r, 1
    elif k == 6:
        if r == 1:
            r = 0
        a.raw(0xB1, rng.choice([0, 0, 1]))                                     # MOV CL, 0|1
        a.raw(0xD3, 0xC0 | rng.choice([0, 1, 2, 3, 4, 5, 7]) << 3 | r)         # shift r, CL
    elif k == 7:
        a.raw(rng.choice([0xF5, 0xF8, 0xF9]))                                  # CMC/CLC/STC
    elif k == 8:
        a.raw(0x3B, 0x46 | r << 3, rng.randrange(0, 0x80, 4))                  # CMP r, [ESI+d]
    elif k == 9:
        a.raw(0x01, 0x46 | s << 3, rng.randrange(0, 0x80, 4))                  # ADD [ESI+d], s
    elif k == 10:
        a.raw(0x80, 0x7E, rng.randrange(0, 0x80), rng.randrange(256))          # CMP byte [ESI+d], imm8
    elif k == 11:
        a.raw(0xB8 | r)                                                        # MOV r, imm32 (no flags)
        a.data(struct.pack("<I", rng.choice([0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF,
                                             rng.getrandbits(32)])))
    else:
        a.raw(0x8D, 0x40 | r << 3 | s, rng.randrange(256))                     # LEA r, [s+d8] (no flags)


def block(rng, a, n, callees, names):
    for _ in range(n):
        k = rng.random()
        if k < 0.55:
            flag_writer(rng, a)
        elif k < 0.8:
            flag_reader(rng, a)
        elif k < 0.9 and callees:
            target = rng.choice(callees)
            if rng.random() < 0.7:
                a.call(target)
            else:                                                              # MOV EDI, f; CALL EDI
                a.items.append(("movedi", target))
                a.raw(0xFF, 0xD7)
            if rng.random() < 0.4:
                flag_reader(rng, a)                                            # reads what the callee left
        else:
            a.raw(0x89, 0x46 | rng.choice(SCRATCH_REGS) << 3, rng.randrange(0, 0x80, 4))  # MOV [ESI+d], r


def function(rng, a, name, callees, names):
    a.label(name)
    if rng.random() < 0.5:
        flag_reader(rng, a)            # reads its caller's flags on entry
    labels = ["%s_L%d" % (name, k) for k in range(rng.randrange(1, 5))]
    for k, lab in enumerate(labels):
        block(rng, a, rng.randrange(1, 6), callees, names)
        shape = rng.random()
        later = labels[k:]
        if shape < 0.5:
            a.jcc(rng.choice(CC), rng.choice(later))
        elif shape < 0.6:
            a.jmp(rng.choice(later))
        elif shape < 0.85:
            # A counted loop: EBP is the counter and nothing else touches it.
            head = "%s_loop%d" % (name, k)
            a.raw(0xBD)
            a.data(struct.pack("<I", rng.randrange(1, 4)))
            a.label(head)
            block(rng, a, rng.randrange(1, 4), [], names)
            if rng.random() < 0.5:
                a.jcc(rng.choice(CC), head + "_skip")
                block(rng, a, 1, [], names)
                a.label(head + "_skip")
            a.raw(0x4D)                                                        # DEC EBP
            a.jcc(5, head)                                                     # JNZ head
        a.label(lab)
        block(rng, a, rng.randrange(0, 3), callees, names)
    if rng.random() < 0.5:
        flag_writer(rng, a)
    if callees and rng.random() < 0.2:
        # A conditional tail jump: taken, the callee's RET is ours.
        a.jcc(rng.choice(CC), rng.choice(callees))
        if rng.random() < 0.5:
            flag_writer(rng, a)
    if callees and rng.random() < 0.25:
        a.jmp(rng.choice(callees))                                             # tail jump: its RET is ours
    else:
        a.raw(0xC3)


def program(seed, base):
    """(code bytes, function addresses) for one random program at `base`."""
    rng = random.Random(seed)
    names = ["p%d_f%d" % (seed, k) for k in range(FUNCS)]
    a = Asm()
    for k, name in enumerate(names):
        function(rng, a, name, names[k + 1:], names)
    labels = {}
    a.assemble(base, labels)
    code = a.emit(base, labels)
    return code, [labels[n] for n in names]


def decode(code, base, start, end):
    import capstone
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    decoder = T.Image.__new__(T.Image)
    lines = []
    for ci in md.disasm(code[start - base:end - base], start):
        ins = decoder.to_insn(ci)
        lines.append("%08x  %s%s" % (ins.addr, ins.mnem, (" " + ",".join(ins.ops)) if ins.ops else ""))
    return "\n".join(lines) + "\n"


class Bytes(NoImage):
    """The program's bytes, for instruction forms that share listing text."""

    def __init__(self, code, base):
        NoImage.__init__(self)
        self.code, self.base_addr = code, base

    def rd8(self, va):
        off = va - self.base_addr
        return self.code[off] if 0 <= off < len(self.code) else None


PLANNED = []
REGISTER_CALLS_INTO_FLAG_READERS = []


def indirect_targets(code, base, addrs):
    """The callees this generator calls through a register (MOV reg,imm; CALL reg)."""
    import re
    bounds = list(addrs) + [base + len(code)]
    text = "\n".join(decode(code, base, a, bounds[k + 1]) for k, a in enumerate(addrs))
    return {int(m, 16) for m in re.findall(r"MOV (E\w\w),0x([0-9a-f]+)\n[0-9a-f]+  CALL \1", text)
            for m in [m[1]]}


def translate_program(code, base, addrs):
    image = Bytes(code, base)
    tr = T.Translator(image, set(addrs), Opts())
    fns = []
    bounds = list(addrs) + [base + len(code)]
    for k, addr in enumerate(addrs):
        fn = T.Function(addr, "f_%08x" % addr, bounds[k + 1] - addr,
                        T.parse_listing_text(decode(code, base, addr, bounds[k + 1])))
        fn.measure(NoImage())
        tr.prepare(fn)
        fns.append(fn)
    # The whole-program flag plan, as the driver computes it once the bodies
    # are final: flags end at CALL/RET except where a
    # caller reads what a callee returns or a callee reads them at entry.
    # A program that reads flags after a call through a register gets no plan
    # (straight-line liveness, as the driver falls back to); PLANNED counts
    # the ones that did, so the plan itself is exercised too.
    #
    # The plan's contract: flags die at a CALL whose target
    # is not a direct one reading them at entry. MSVC code never passes flags
    # into a call; this generator does, through a register, into callees that
    # read them at entry. Such a program is outside the contract (the flags it
    # hands over would not be stored), so it is translated without the plan,
    # straight-line, and REGISTER_CALLS_INTO_FLAG_READERS counts it.
    if tr.plan_flags(fns):
        if indirect_targets(code, base, addrs) & tr.flag_entry:
            REGISTER_CALLS_INTO_FLAG_READERS.append(base)
            tr.flag_returning = tr.flag_entry = None
        else:
            PLANNED.append(base)
    return "\n".join("\n".join(tr.translate(fn)) for fn in fns)


@pytest.fixture(scope="module")
def built():
    clang = shutil.which("clang")
    if clang is None:
        pytest.skip("clang is not on PATH")
    if platform.system() == "Windows":
        pytest.skip("the instruction harness builds as a POSIX shared library")
    progs, parts, addrs_all = [], ['#include "x86.h"',
                                   "#define CALL_FN(a) fn_##a(c)",
                                   "#define TAIL_FN(a) fn_##a(c)", ""], []
    arena = 0x01000000          # programs live above the insns arena's range
    for k, seed in enumerate(SEEDS):
        base = arena + k * STRIDE
        code, addrs = program(seed, base)
        assert len(code) <= STRIDE, "program %d is %d bytes" % (seed, len(code))
        progs.append((seed, base, code, addrs))
        addrs_all += addrs
    parts += ["void fn_%08x(X86 *c);" % a for a in addrs_all]
    for seed, base, code, addrs in progs:
        parts.append("/* program %d */\n%s\n" % (seed, translate_program(code, base, addrs)))
    work = tempfile.mkdtemp(prefix="translate-flags-fuzz-")
    with open(os.path.join(work, "synth.c"), "w") as fh:
        fh.write("\n".join(parts))
    with open(os.path.join(work, "table.c"), "w") as fh:
        fh.write('#include "x86.h"\n')
        fh.write("".join("void fn_%08x(X86 *c);\n" % a for a in addrs_all))
        # Every return lands in the arena or at the harness's own return.
        fh.write("int recomp_is_call_return(uint32_t t) { return t == 0x%08xu || "
                 "(t >= 0x%08xu && t < 0x%08xu); }\n" % (MAGIC_RET, arena, arena + PROGRAMS * STRIDE))
        fh.write("int32_t recomp_index_of(uint32_t t) { switch (t) {\n")
        fh.write("".join("case 0x%08xu: return %d;\n" % (a, k) for k, a in enumerate(addrs_all)))
        fh.write("default: return -1; } }\n")
        fh.write("void recomp_call(X86 *c, uint32_t t) { switch (t) {\n")
        fh.write("".join("case 0x%08xu: fn_%08x(c); return;\n" % (a, a) for a in addrs_all))
        fh.write("default: recomp_unknown_call(c, t); } }\n")
        fh.write("void recomp_jump(X86 *c, uint32_t t) { if (t == 0x%08xu) { c->eip = t; return; } "
                 "recomp_call(c, t); }\n" % MAGIC_RET)
    lib = os.path.join(work, "libflagfuzz" + (".dylib" if platform.system() == "Darwin" else ".so"))
    subprocess.check_call([clang, "-O1", "-std=c11", "-w", "-fPIC", "-shared",
                           "-I", os.path.join(ROOT, "runtime"), os.path.join(HERE, "harness.c"),
                           os.path.join(work, "synth.c"), os.path.join(work, "table.c"), "-o", lib])
    return Native(lib), progs


class FuzzEmu(Emu):
    def __init__(self, arena, size):
        Emu.__init__(self)
        self.u.mem_map(arena, (size + 0xFFF) & ~0xFFF)


def test_random_branchy_programs_match_unicorn(built):
    native, progs = built
    # Many programs get a whole-program flag plan (about 45%); the rest run
    # straight-line (no plan, or outside its contract).
    assert len(PLANNED) >= len(progs) // 4, (len(PLANNED), len(progs))
    arena = progs[0][1]
    emu = FuzzEmu(arena, PROGRAMS * STRIDE)
    failures = []
    for seed, base, code, addrs in progs:
        case = Case("program %d" % seed, addrs[0], [], code.hex())
        rng = random.Random(seed * 7919)
        for _ in range(RUNS):
            setup = lambda r: {"regs": {"ESI": DATA, "EBP": 0},
                               "mem": [(DATA, bytes(r.getrandbits(8) for _ in range(0x100)))]}
            case.setup = setup
            try:
                # A planned program's flags die at its final RET (no caller
                # reads them); everything they fed - branches, SETcc, ADC/SBB,
                # PUSHFD, the callees - still lands in registers and memory.
                run_once(case, native, emu, rng, flags=base not in PLANNED)
            except AssertionError as e:
                failures.append("program %d: %s" % (seed, str(e).splitlines()[0]))
                break
    assert not failures, "\n".join(failures[:10])


def test_the_programs_exercise_what_they_claim():
    """Guard against a generator that drifts into testing nothing: the
    programs must call, loop, and store fewer flags than eager emission."""
    code, addrs = program(1, 0x01000000)
    text = translate_program(code, 0x01000000, addrs)
    assert "fn_%08x(c)" % addrs[1] in text or "CALL_FN(" in text
    assert "goto L_" in text
    eager = Opts()
    eager.eager_flags = True
    image = Bytes(code, 0x01000000)
    tr = T.Translator(image, set(addrs), eager)
    bounds = list(addrs) + [0x01000000 + len(code)]
    stores = 0
    for k, addr in enumerate(addrs):
        fn = T.Function(addr, "f", bounds[k + 1] - addr,
                        T.parse_listing_text(decode(code, 0x01000000, addr, bounds[k + 1])))
        fn.measure(NoImage())
        tr.prepare(fn)
        stores += "\n".join(tr.translate(fn)).count("c->eflags_")
    assert text.count("c->eflags_") < stores
