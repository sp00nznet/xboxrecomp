"""shl/shr/sar by cl leave the flags alone when the masked count is zero.

x86 masks the count to five bits and, at a masked count of zero, changes
neither the destination nor any flag. _lift_shift and _lift_sar wrote the
result snapshot (_fa/_fas) unconditionally, so `shl eax, cl` with cl = 0 or
cl = 32 replaced the snapshot an earlier flag setter had left there.
shld/shrd already keep their snapshot inside the count guard; these now do
the same, with the count taken into _c before the write, because
`shl ecx, cl` overwrites its own count.

The behaviour test lifts a real cmp followed by each shift form, at every
width and for a register and a memory destination, and runs it across counts
0..40: the flag state (_fa, _fas, _fb, _fbs, _cf) must survive a masked zero
and must be the shift's result otherwise, and the shifted value must match
x86. The negative control removes the guard again and requires the sweep to
fail at cl = 0 and cl = 32.

It checks the flag state only, not what a later jcc decides: the lift still
treats the shift as the setter, so after `cmp edx, ebx; shl eax, cl` with
cl = 0 a `je` evaluates `_fa == 0` (edx == 0), not edx == ebx.
"""

import re
import subprocess
import tempfile
from pathlib import Path

import pytest

from .c_fixture import command, compiler
from .disasm import Instruction, Operand
from .lifter import Lifter

_PRELUDE = r"""
#include <stdint.h>
#include <stdio.h>
static uint32_t eax, ebx, ecx, edx;
static uint32_t _fa, _fb;
static int32_t _fas, _fbs;
static int _cf;
static uint8_t ram[16];
#define MEM8(a)  (*(volatile uint8_t *)(ram + (a)))
#define MEM16(a) (*(volatile uint16_t *)(ram + (a)))
#define MEM32(a) (*(volatile uint32_t *)(ram + (a)))
#define LO8(r)  ((uint8_t)((r) & 0xFF))
#define LO16(r) ((uint16_t)((r) & 0xFFFF))
#define SET_LO8(r, v)  ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
#define SET_LO16(r, v) ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))
static const uint32_t vals[] = {
    0u, 1u, 0x7Fu, 0x80u, 0xFFu, 0x8000u, 0xFFFFu, 0x80000000u,
    0xFFFFFFFFu, 0xDEADBEEFu, 0x12345678u };
#define NV (sizeof vals / sizeof vals[0])
"""

_AREG = {1: "al", 2: "ax", 4: "eax"}
_MASK = {1: 0xFF, 2: 0xFFFF, 4: 0xFFFFFFFF}
_MNEMONICS = ("shl", "shr", "sar")


def _reg(name):
    return Operand(type="reg", reg=name)


def _lift(mnemonic, ops):
    lifter = Lifter()
    lifter.needs_cf = True
    insn = Instruction(0, 3, mnemonic, "", "", operands=ops)
    return "\n".join(lifter.lift_instruction(insn))


def _shift_ops(width, memory):
    dst = (Operand(type="mem", mem_disp=0, mem_size=width) if memory
           else _reg(_AREG[width]))
    return [dst, _reg("cl")]


def _reference(mnemonic, width):
    bits = width * 8
    if mnemonic == "shl":
        return "(uint32_t)((uint64_t)d << n)"
    if mnemonic == "shr":
        return "(d >> n)"
    return "(uint32_t)((int32_t)(int%d_t)d >> n)" % bits


def _source(mnemonic, width, memory, shift):
    mask = "0x%Xu" % _MASK[width]
    cmp = _lift("cmp", [_reg("edx"), _reg("ebx")])
    if memory:
        load = "MEM%d(0) = (uint%d_t)d;" % (width * 8, width * 8)
        read = "MEM%d(0)" % (width * 8)
    else:
        load, read = "eax = d;", "(eax & %s)" % mask
    return _PRELUDE + r"""
static int failures;
static void check(uint32_t d, uint32_t c, uint32_t x, uint32_t y)
{
    uint32_t n = c & 31u, want;
    uint32_t fa, fb, cf; int32_t fas, fbs;
    edx = x; ebx = y;
    %(cmp)s
    fa = _fa; fb = _fb; fas = _fas; fbs = _fbs; cf = (uint32_t)_cf;
    %(load)s ecx = c;
    %(shift)s
    d &= %(mask)s;
    want = (%(ref)s) & %(mask)s;
    if (n == 0) want = d;
    if ((%(read)s) != want) {
        if (failures++ < 12)
            printf("value d=0x%%X c=%%u got 0x%%X want 0x%%X\n",
                   d, c, (unsigned)(%(read)s), want);
    } else if (n == 0 && (_fa != fa || _fas != fas || _fb != fb
                          || _fbs != fbs || (uint32_t)_cf != cf)) {
        if (failures++ < 12)
            printf("flags d=0x%%X c=%%u _fa 0x%%X was 0x%%X\n",
                   d, c, _fa, fa);
    } else if (n != 0 && _fa != want) {
        if (failures++ < 12)
            printf("result d=0x%%X c=%%u _fa 0x%%X want 0x%%X\n",
                   d, c, _fa, want);
    }
}

int main(void)
{
    for (unsigned i = 0; i < NV; i++)
        for (uint32_t c = 0; c <= 40; c++) {
            check(vals[i], c, 5u, 7u);
            check(vals[i], c, 0xFFFFFFFFu, 0u);
        }
    return failures ? 1 : 0;
}
""" % {"cmp": cmp, "load": load, "shift": shift, "mask": mask,
       "ref": _reference(mnemonic, width), "read": read}


def _run(source):
    cc = compiler()
    if not cc:
        pytest.skip("C compiler unavailable")
    with tempfile.TemporaryDirectory() as temp:
        src = Path(temp) / "test.c"
        src.write_text(source)
        exe = Path(temp) / "test.exe"
        built = subprocess.run(command(cc, [src], exe),
                               capture_output=True, text=True)
        assert built.returncode == 0, built.stderr
        return subprocess.run([str(exe)], capture_output=True, text=True)


def _unguarded(text):
    """The lifter's own output with the count guard on the snapshot removed,
    which is what it emitted before."""
    return re.sub(r"if \(_c\) \{ (_fa = [^}]*) \}", r"\1", text)


_CASES = [(m, w, mem) for m in _MNEMONICS for w in (1, 2, 4)
          for mem in (False, True)]


@pytest.mark.parametrize("mnemonic,width,memory", _CASES)
def test_masked_zero_count_keeps_the_flags(mnemonic, width, memory):
    shift = _lift(mnemonic, _shift_ops(width, memory))
    ran = _run(_source(mnemonic, width, memory, shift))
    assert ran.returncode == 0, ran.stdout + ran.stderr


@pytest.mark.parametrize("mnemonic", _MNEMONICS)
def test_cl_count_guards_the_snapshot(mnemonic):
    text = _lift(mnemonic, _shift_ops(4, False))
    assert "uint32_t _c = ((LO8(ecx)) & 31u);" in text
    assert re.search(r"if \(_c\) \{ _fa = ", text), text
    # No unguarded snapshot is left beside the guarded one.
    assert text.count("_fa = ") == 1, text


@pytest.mark.parametrize("mnemonic", _MNEMONICS)
def test_count_is_read_before_shl_ecx_cl_writes_it(mnemonic):
    text = _lift(mnemonic, [_reg("ecx"), _reg("cl")])
    lines = text.splitlines()
    assert lines[0].startswith("{ uint32_t _c = ((LO8(ecx)) & 31u);"), text
    write = next(i for i, line in enumerate(lines) if "ecx = " in line
                 and "_c =" not in line)
    assert "LO8(ecx)" not in "\n".join(lines[write:]), text


@pytest.mark.parametrize("mnemonic", _MNEMONICS)
def test_immediate_counts_are_unchanged(mnemonic):
    text = _lift(mnemonic, [_reg("eax"), Operand(type="imm", imm=3)])
    assert "uint32_t _c" not in text and "if (_c)" not in text
    assert text.splitlines()[-1].startswith("_fa = "), text


@pytest.mark.parametrize("mnemonic", _MNEMONICS)
def test_negative_control_the_unguarded_snapshot_is_caught(mnemonic):
    shift = _unguarded(_lift(mnemonic, _shift_ops(4, False)))
    assert "if (_c) {" not in shift
    ran = _run(_source(mnemonic, 4, False, shift))
    assert ran.returncode == 1, ran.stdout + ran.stderr
    assert " c=0 " in ran.stdout and " c=32 " in ran.stdout, ran.stdout
