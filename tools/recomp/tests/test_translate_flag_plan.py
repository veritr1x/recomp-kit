"""The whole-program flag plan (translate.py plan_flags) on hand-built bodies.

    .venv/bin/python -m pytest -q tools/recomp/tests/test_translate_flag_plan.py

The xfail cases are exits and entries the plan does not follow yet; each is
the minimal form of a program test_translate_flags_fuzz.py finds in a longer
sweep (a register or memory value that differs from Unicorn because a flag
read after a call was never stored).
"""
import os
import struct
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(ROOT, "tools/recomp"))
sys.path.insert(0, HERE)
import translate as T  # noqa: E402
from test_translate_flags_fuzz import Bytes, decode  # noqa: E402
from test_translate_insns import NoImage, Opts  # noqa: E402

BASE = 0x01000000


def plan(code, starts, extents=None):
    """Translator and functions for `code` at BASE; `starts` are function
    addresses, each body running to the next start (or `extents[addr]`)."""
    image = Bytes(code, BASE)
    tr = T.Translator(image, set(starts), Opts())
    bounds = sorted(starts) + [BASE + len(code)]
    fns = []
    for a in starts:
        lo, hi = (extents or {}).get(a, (a, bounds[bounds.index(a) + 1]))
        fn = T.Function(a, "f_%08x" % a, hi - lo, T.parse_listing_text(decode(code, BASE, lo, hi)))
        fn.measure(NoImage())
        tr.prepare(fn)
        fns.append(fn)
    return tr, fns


def rel(frm, size, to):
    return struct.pack("<i", to - (frm + size))


@pytest.mark.xfail(strict=True, reason="plan_flags follows only an unconditional JMP out of a "
                   "returning body, not a Jcc, jump table, PUSH/RET or fall-through")
def test_conditional_tail_jump_out_of_a_returning_body_returns_flags_too():
    # f0: CALL f1; JZ +1; NOP; RET   f1: CMP EAX,5; JZ f2; RET   f2: XOR ECX,ECX; RET
    f0, f1, f2 = BASE, BASE + 0x10, BASE + 0x20
    code = bytearray(b"\x90" * 0x30)
    code[0:5] = b"\xe8" + rel(f0, 5, f1)
    code[5:9] = b"\x74\x01\x90\xc3"
    code[0x10:0x13] = b"\x83\xf8\x05"
    code[0x13:0x19] = b"\x0f\x84" + rel(f1 + 3, 6, f2)
    code[0x19] = 0xC3
    code[0x20:0x23] = b"\x31\xc9\xc3"
    tr, fns = plan(bytes(code), [f0, f1, f2])
    assert tr.plan_flags(fns)
    assert {f1, f2} <= tr.flag_returning


@pytest.mark.xfail(strict=True, reason="flag_entry holds function starts only, not an "
                   "alternate entry another body reaches by a direct CALL/JMP/Jcc")
def test_an_alternate_entry_that_reads_flags_keeps_them_at_the_call():
    # f0: CMP EAX,1; CALL f1+3; RET   f1: XOR EAX,EAX; SETZ AL (f1+3 reads ZF first); RET
    f0, f1 = BASE, BASE + 0x10
    alt = f1 + 2
    code = bytearray(b"\x90" * 0x20)
    code[0:3] = b"\x83\xf8\x01"
    code[3:8] = b"\xe8" + rel(f0 + 3, 5, alt)
    code[8] = 0xC3
    code[0x10:0x16] = b"\x31\xc0\x0f\x94\xc0\xc3"
    tr, fns = plan(bytes(code), [f0, f1])
    assert tr.plan_flags(fns)
    assert alt in tr.flag_entry
    live = tr.liveness_global(fns[0])[1]
    assert "zf" in live[0]           # the CMP's ZF reaches the call


def test_a_trap_after_an_indirect_call_keeps_the_plan():
    # CMP EAX,5; CALL EAX; INT3 - the INT3 sees every flag, but nothing here reads
    # what the callee left, so the image keeps its plan.
    code = b"\x83\xf8\x05\xff\xd0\xcc"
    tr, fns = plan(code, [BASE])
    assert tr.plan_flags(fns)


@pytest.mark.xfail(strict=True, reason="plan_flags reads entry liveness at the body's lowest "
                   "address, not at its entry instruction")
def test_entry_reads_are_taken_at_the_entry_not_the_lowest_address():
    # Body [BASE, +8) with its entry at BASE+4: below it `SETZ AL; RET`
    # (reads ZF), the entry itself `XOR EAX,EAX; RET` (reads nothing).
    entry = BASE + 4
    code = b"\x0f\x94\xc0\xc3\x31\xc0\xc3\x90"
    tr, fns = plan(code, [entry], extents={entry: (BASE, BASE + 8)})
    assert fns[0].insns[0].addr == BASE
    assert tr.plan_flags(fns)
    assert entry not in tr.flag_entry
