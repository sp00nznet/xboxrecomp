"""CF after `rol`/`ror` tests the count the rotate used, not the count after it.

The CF statement runs after the write, and it decides on `(count & 31) != 0`.
When the destination is part of ecx and the count is cl (`rol cl, cl`,
`ror ecx, cl`), the write has already replaced the count: a rotate by a
non-zero count whose result has a zero low five bits would leave CF alone,
and a zero count could still set it. The count is read once, before the write.

Every other form emits exactly the text it did before, so gen does not move
for the sites that exist today.
"""

import unittest

from .disasm import Instruction, Operand
from .lifter import Lifter


def _lift(mnemonic, dst, cnt, needs_cf=True):
    src = Operand(type="reg", reg=cnt) if isinstance(cnt, str) else Operand(type="imm", imm=cnt)
    ops = [Operand(type="reg", reg=dst), src]
    insn = Instruction(0, 2, mnemonic, f"{dst}, {cnt}", "", operands=ops)
    lifter = Lifter()
    lifter.needs_cf = needs_cf
    return lifter.lift_instruction(insn)


class RotateCfCountTest(unittest.TestCase):
    def test_count_is_taken_before_an_ecx_destination_is_written(self):
        for m in ("rol", "ror"):
            for dst in ("cl", "ch", "cx", "ecx"):
                with self.subTest(m=m, dst=dst):
                    lines = _lift(m, dst, "cl")
                    self.assertTrue(lines[0].startswith("{ uint32_t _rn = (uint32_t)(LO8(ecx));"), lines)
                    write, cf = lines[1], lines[-1]
                    self.assertIn("_rn", write)
                    self.assertIn("if ((_rn) & 31u) _cf", cf)
                    # The negative control: the CF test must not re-read cl.
                    self.assertNotIn("LO8(ecx)) & 31u", cf)
                    self.assertTrue(cf.endswith("}"))

    def test_other_forms_are_unchanged(self):
        for dst, cnt in (("al", "cl"), ("eax", "cl"), ("cl", 3), ("ecx", 1)):
            with self.subTest(dst=dst, cnt=cnt):
                text = " ".join(_lift("rol", dst, cnt))
                self.assertNotIn("_rn", text)
        self.assertEqual(len(_lift("rol", "eax", "cl")), 2)

    def test_no_snapshot_without_a_cf_consumer(self):
        self.assertNotIn("_rn", " ".join(_lift("rol", "cl", "cl", needs_cf=False)))


if __name__ == "__main__":
    unittest.main()
