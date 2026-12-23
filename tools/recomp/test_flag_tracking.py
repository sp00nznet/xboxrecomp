"""A compare must survive what writes no flag, and the carry must be declared.

An instruction missing from _EFLAGS_PRESERVE made the tracker forget the
compare before it. The branch after it then read `_flags`, which nothing
assigns, so `cmp eax, ecx; rdtsc; jl` never jumped.

And a carry that reaches its reader along a jump came out as `_cf` used but
not declared: that file did not compile.
"""
import pytest

from tools.recomp import config
from tools.recomp.translator import FunctionTranslator

BASE = 0x10000


def _translate(code):
    image = bytes.fromhex(code)
    config._install([config.Section(".text", BASE, len(image), 0, len(image), True)],
                    entry_point=BASE, kernel_thunk_addr=BASE, origin="flag-tracking")
    db = {BASE: {"start": hex(BASE), "end": BASE + len(image), "_addr": BASE,
                 "size": len(image)}}
    return FunctionTranslator(image, db).translate_function(BASE, db[BASE])


@pytest.mark.parametrize("name, code", [
    ("rdtsc", "0f31"), ("xlatb", "d7"), ("in al, dx", "ec"), ("out dx, al", "ee"),
    ("lfence", "0faee8"), ("mfence", "0faef0"), ("sfence", "0faef8"),
    ("prefetchnta [eax]", "0f1800"), ("movntps [eax], xmm0", "0f2b00"),
    ("cvtpi2ps xmm0, mm0", "0f2ac0"), ("xorpd xmm0, xmm1", "660f57c1"),
])
def test_an_instruction_that_writes_no_flag_keeps_the_compare(name, code):
    # cmp eax, ecx; <name>; jl +1; ret; ret
    text = _translate("39c8" + code + "7c01c3c3")
    assert "CMP_L(_fas, _fbs)" in text, text


@pytest.mark.parametrize("first, reader", [
    ("01c8", "72f3"),       # add eax, ecx ... jb
    ("d1e0", "7cf3"),       # shl eax, 1 ... jl
    ("a690", "72f3"),       # cmpsb; nop ... jb
])
def test_a_carry_that_arrives_along_a_jump_is_declared(first, reader):
    # <first>; jmp L; M: cmp edx, 5; je E; mov edx, 1; ret; L: <reader> M; E: ret
    text = _translate(first + "eb0b" "83fa05" "7408" "ba01000000" "c3" + reader + "c3")
    assert text.count("int _cf =") == 1, text
    assert text.count("_cf =") >= 2, text       # and written, not only declared
