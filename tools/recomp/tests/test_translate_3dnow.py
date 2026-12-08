"""3DNow! and RDPMC: games of the late 1990s have both beside ordinary x87 code.

Its renderer carries a 3DNow! path that recomp_cpuid never advertises, so it is
never run; but FEMMS and the 3DNow! PREFETCH share a function with the x87 path,
and one unhandled mnemonic lost the whole function. Its profiler reads RDPMC.
"""
from test_translate_insns import Case, T, translate_case

BASE = 0x0D02F600


def test_femms_marks_the_x87_registers_empty_as_emms_does():
    text = translate_case(Case("femms", BASE, [(0, "FEMMS"), (2, "RET")], "0f 0e c3"))
    assert "c->fpu_tag = 0xffffu;" in text


def test_3dnow_prefetch_is_a_hint():
    text = translate_case(Case("prefetch", BASE + 0x100,
                               [(0, "PREFETCH byte ptr [ECX]"), (3, "PREFETCHW byte ptr [ECX]"), (6, "RET")],
                               "0f 0d 01 0f 0d 09 c3"))
    assert "recomp_unmodelled" not in text


def test_rdpmc_reads_the_rising_counter():
    text = translate_case(Case("rdpmc", BASE + 0x200, [(0, "RDPMC"), (2, "RET")], "0f 33 c3"))
    assert "recomp_rdtsc(c);" in text
