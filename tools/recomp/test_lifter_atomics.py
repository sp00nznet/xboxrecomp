"""lock xadd / lock cmpxchg are InterlockedIncrement and friends.

Both used to fall through to a TODO comment: a reference count that never
moved and a compare-and-swap that never swapped. That was harmless while every
guest thread ran synchronously, and stopped being harmless once the runtime
began spawning real host threads for a title's workers.

Lowering them to a plain read-modify-write would not do either: a racing
sequence is the exact bug these instructions exist to prevent.

The same holds for the other instructions a lock prefix is allowed on, `lock
or` and `lock bts` among them. They were not translated at all.
tools/conformance checks their results and flags against the processor; the
test at the end of this file checks that no other thread gets in between.
"""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from . import c_fixture
from .disasm import BasicBlock, Instruction, Operand
from .lifter import BT_MODIFY, Lifter, _LOCKABLE, lift_basic_block


def _mem_ecx(size=4, disp=0):
    return Operand(type="mem", mem_base="ecx", mem_index=None, mem_scale=1,
                   mem_disp=disp, mem_size=size)


def _lift(mnemonic, src_reg="eax"):
    insn = Instruction(0, 3, mnemonic, "dword ptr [ecx], %s" % src_reg, "0fc101")
    insn.operands = [_mem_ecx(), Operand(type="reg", reg=src_reg)]
    lifted, _ = lift_basic_block(
        Lifter(), BasicBlock(start=0, instructions=[insn]))
    return chr(10).join(lifted)


class AtomicLiftTest(unittest.TestCase):
    def test_xadd_is_atomic_and_returns_the_old_value(self):
        generated = _lift("xadd", "edx")
        self.assertIn("RECOMP_ATOMIC_ADD32", generated)
        self.assertIn("_old", generated)
        self.assertNotIn("TODO", generated)

    def test_cmpxchg_is_a_real_compare_and_swap(self):
        generated = _lift("cmpxchg", "edx")
        self.assertIn("RECOMP_ATOMIC_CAS32", generated)
        # eax is only replaced when the comparand did not match.
        self.assertIn("if (_old != _cmp) eax = _old;", generated)
        self.assertNotIn("TODO", generated)

    def test_cmpxchg_snapshots_the_flags_before_touching_eax(self):
        # The ZF a following jz reads must come from the compare cmpxchg did,
        # not from eax after it may have been overwritten.
        generated = _lift("cmpxchg", "edx")
        # It compares eax with memory, in that order: the reverse would swap
        # the answers of ja and jb.
        cmp_at = generated.index("_fa = _cmp; _fb = _old;")
        eax_at = generated.index("if (_old != _cmp) eax = _old;")
        self.assertLess(cmp_at, eax_at)

    def test_lock_prefixed_forms_lift_the_same_way(self):
        for m in ("lock xadd", "lock cmpxchg"):
            with self.subTest(mnemonic=m):
                generated = _lift(m, "edx")
                self.assertNotIn("TODO", generated)
                self.assertIn("RECOMP_ATOMIC_", generated)


def _locked(mnemonic, size=4, disp=0, src=1):
    ops = [_mem_ecx(size, disp)]
    if mnemonic not in ("inc", "dec", "neg", "not"):
        ops.append(Operand(type="imm", imm=src))
    return Instruction(0, 4, "lock " + mnemonic, "", "", operands=ops)


class LockedReadModifyWriteTest(unittest.TestCase):
    def test_every_form_is_a_compare_and_swap_at_its_width(self):
        for m in sorted(_LOCKABLE):
            for size in (2, 4) if m in BT_MODIFY else (1, 2, 4):
                with self.subTest(mnemonic=m, size=size):
                    lifter = Lifter()
                    out = "\n".join(
                        lifter.lift_instruction(_locked(m, size)))
                    self.assertIn(f"RECOMP_ATOMIC_CAS{size * 8}(", out)
                    self.assertEqual(lifter.unimplemented, {})

    def test_the_flags_are_those_of_the_bare_instruction(self):
        for m in sorted(_LOCKABLE - {"not"}):
            with self.subTest(mnemonic=m):
                _, state = lift_basic_block(Lifter(), BasicBlock(
                    start=0, instructions=[_locked(m)]))
                self.assertEqual(state[0], m)

    @unittest.skipIf(sys.platform == "win32", "the program uses pthreads")
    @unittest.skipUnless(c_fixture.compiler(), "no C compiler")
    def test_no_update_is_lost_between_threads(self):
        body = "\n".join(
            line for insn in (_locked("inc"), _locked("sub", 2, 4),
                              _locked("add", 1, 8, 3), _locked("btc", 4, 12, 5),
                              _locked("xor", 4, 16, 0x81))
            for line in Lifter().lift_instruction(insn))
        with tempfile.TemporaryDirectory() as d:
            source, program = Path(d, "t.c"), Path(d, "t")
            source.write_text(THREADS % body, encoding="utf-8")
            subprocess.run(c_fixture.command(
                c_fixture.compiler(), [source], program,
                include_dirs=[Path(__file__).parents[2] / "templates/runtime"],
                gnu_flags=["-pthread"]), check=True)
            out = subprocess.run([program], check=True, capture_output=True,
                                 text=True, timeout=120).stdout
        # Four threads, 50001 rounds each: 200004 increments, as many
        # decrements of a word, 600012 on a byte, and an even number of flips.
        self.assertEqual(out.split(), ["200004", str(-200004 & 0xFFFF),
                                       str(600012 & 0xFF), "0", "0"])


THREADS = r"""
#include "recomp_types.h"
#include <pthread.h>
#include <stdio.h>

ptrdiff_t g_xbox_mem_offset;
static _Alignas(16) uint8_t g_guest[32];

static void *worker(void *arg)
{
    uint32_t ecx = 0, _fa = 0, _fb = 0;
    int32_t _fas = 0, _fbs = 0;
    for (int n = 0; n < 50001; n++) {
%s
    }
    (void)_fa; (void)_fb; (void)_fas; (void)_fbs;
    return arg;
}

int main(void)
{
    pthread_t t[4];
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)g_guest;
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    printf("%%u %%u %%u %%u %%u\n", MEM32(0), MEM16(4), MEM8(8), MEM32(12), MEM32(16));
    return 0;
}
"""
