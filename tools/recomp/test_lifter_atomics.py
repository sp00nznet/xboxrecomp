"""lock xadd / lock cmpxchg are InterlockedIncrement and friends.

Both used to fall through to a TODO comment: a reference count that never
moved and a compare-and-swap that never swapped. That was harmless while every
guest thread ran synchronously, and stopped being harmless once the runtime
began spawning real host threads for a title's workers.

Lowering them to a plain read-modify-write would not do either: a racing
sequence is the exact bug these instructions exist to prevent.
"""
import unittest

from .disasm import BasicBlock, Instruction, Operand
from .lifter import Lifter, lift_basic_block


def _mem_ecx():
    return Operand(type="mem", mem_base="ecx", mem_index=None, mem_scale=1,
                   mem_disp=0, mem_size=4)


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
        cmp_at = generated.index("_fa = _old; _fb = _cmp;")
        eax_at = generated.index("if (_old != _cmp) eax = _old;")
        self.assertLess(cmp_at, eax_at)

    def test_lock_prefixed_forms_lift_the_same_way(self):
        for m in ("lock xadd", "lock cmpxchg"):
            with self.subTest(mnemonic=m):
                generated = _lift(m, "edx")
                self.assertNotIn("TODO", generated)
                self.assertIn("RECOMP_ATOMIC_", generated)


def _lift_ops(mnemonic, ops):
    insn = Instruction(0, 2, mnemonic, "", "8701")
    insn.operands = ops
    lifted, _ = lift_basic_block(
        Lifter(), BasicBlock(start=0, instructions=[insn]))
    return chr(10).join(lifted)


def _mem(size=4, base="ecx", disp=0):
    return Operand(type="mem", mem_base=base, mem_index=None, mem_scale=1,
                   mem_disp=disp, mem_size=size)


class XchgLiftTest(unittest.TestCase):
    """xchg with a memory operand is locked without a prefix: it is the x86
    test-and-set (CRI's ADX try-lock takes its lock with one). A load then a
    store lets two host threads both read the lock free and both take it."""

    def test_dword_xchg_is_atomic_in_either_operand_order(self):
        for ops in ([_mem(), Operand(type="reg", reg="eax")],
                    [Operand(type="reg", reg="eax"), _mem()]):
            with self.subTest(first=ops[0].type):
                generated = _lift_ops("xchg", ops)
                self.assertIn("RECOMP_ATOMIC_XCHG32(XBOX_PTR(_xa), _xv)",
                              generated)
                self.assertIn("eax = _xv;", generated)

    def test_narrow_forms_use_their_own_width(self):
        cases = {1: ("al", "RECOMP_ATOMIC_XCHG8", "SET_LO8(eax, _xv);"),
                 2: ("dx", "RECOMP_ATOMIC_XCHG16", "SET_LO16(edx, _xv);")}
        for size, (reg, macro, setter) in cases.items():
            with self.subTest(size=size):
                generated = _lift_ops(
                    "xchg", [_mem(size), Operand(type="reg", reg=reg)])
                self.assertIn(macro, generated)
                self.assertIn(setter, generated)

    def test_lock_prefixed_xchg_lifts_the_same_way(self):
        generated = _lift_ops("lock xchg",
                              [_mem(), Operand(type="reg", reg="edx")])
        self.assertIn("RECOMP_ATOMIC_XCHG32", generated)
        self.assertNotIn("TODO", generated)

    def test_hardware_windows_keep_the_plain_access(self):
        # The MMIO fault decoders understand loads and stores, not host
        # atomics, so an address in the windows takes the plain arm.
        generated = _lift_ops("xchg", [_mem(), Operand(type="reg", reg="eax")])
        self.assertIn("if (_xa <= 0xFCFFFFFCu)", generated)
        self.assertIn("MEM32(_xa) = _xv;", generated)
        apu = Operand(type="mem", mem_base=None, mem_index=None, mem_scale=1,
                      mem_disp=0xFE820010, mem_size=4)
        generated = _lift_ops("xchg", [apu, Operand(type="reg", reg="eax")])
        self.assertNotIn("RECOMP_ATOMIC_", generated)
        self.assertIn("MEM32(0xFE820010u) = _xv;", generated)

    def test_constant_ram_address_needs_no_runtime_check(self):
        ram = Operand(type="mem", mem_base=None, mem_index=None, mem_scale=1,
                      mem_disp=0x2A1D30, mem_size=4)
        generated = _lift_ops("xchg", [ram, Operand(type="reg", reg="eax")])
        self.assertIn("RECOMP_ATOMIC_XCHG32", generated)
        self.assertNotIn("if (_xa", generated)

    def test_register_pair_is_unchanged(self):
        generated = _lift_ops("xchg", [Operand(type="reg", reg="eax"),
                                       Operand(type="reg", reg="ebx")])
        self.assertNotIn("RECOMP_ATOMIC_", generated)
        self.assertIn("ebx = _tmp;", generated)
