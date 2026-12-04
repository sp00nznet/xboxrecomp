import unittest

from .disasm import BasicBlock, Instruction
from .lifter import Lifter, lift_basic_block


def _lift(*instructions):
    lifted, _ = lift_basic_block(
        Lifter(), BasicBlock(start=0, instructions=list(instructions)))
    return "\n".join(lifted)


_STOS = (("rep stosb", "f3aa", 1, "LO8(eax)"),
         ("rep stosw", "66f3ab", 2, "LO16(eax)"),
         ("rep stosd", "f3ab", 4, "eax"))


class RepStosLifterTest(unittest.TestCase):
    """rep stos fills through a host pointer only below the hardware windows.

    The windows from 0xFD000000 up are PAGE_NOACCESS and serviced by a fault
    handler that decodes ordinary moves. rep stosb used to memset with no
    range check at all, so a fill reaching the APU window at 0xFE800000 was
    a decode failure and a fatal; stosd and stosw were always the element
    loop, reloading eax, ecx and edi from TLS for every element.
    """

    def test_fast_arm_is_bounded_in_64_bits_and_forward_only(self):
        for text, raw, size, _ in _STOS:
            with self.subTest(text):
                generated = _lift(Instruction(0, 2, text, "", raw))
                self.assertIn(
                    f"if (!g_df && (uint64_t)_e + (uint64_t)_c * {size}u"
                    " <= 0xFD000000u) {", generated)

    def test_registers_are_read_once_into_locals(self):
        for text, raw, size, value in _STOS:
            with self.subTest(text):
                generated = _lift(Instruction(0, 2, text, "", raw))
                self.assertIn(
                    f"{{ uint32_t _c = ecx, _e = edi; uint{size * 8}_t _v = {value};",
                    generated)
                # Neither loop reads the guest registers per element.
                self.assertNotIn("= eax;", generated.replace("_v = eax;", ""))
                self.assertNotIn("_i < ecx", generated)

    def test_fast_arm_stores_through_a_host_pointer(self):
        self.assertIn("memset((void*)XBOX_PTR(_e), _v, _c);",
                      _lift(Instruction(0, 2, "rep stosb", "", "f3aa")))
        for text, raw, size, _ in _STOS[1:]:
            with self.subTest(text):
                generated = _lift(Instruction(0, 2, text, "", raw))
                bits = size * 8
                self.assertIn(f"uint{bits}_t *_p = (uint{bits}_t*)XBOX_PTR(_e);",
                              generated)
                self.assertIn("_p[_i] = _v;", generated)
                self.assertNotIn("memset", generated)

    def test_everything_else_is_the_element_loop_by_the_direction_flag(self):
        for text, raw, size, _ in _STOS:
            with self.subTest(text):
                generated = _lift(Instruction(0, 2, text, "", raw))
                self.assertIn(f"int32_t _st = RECOMP_DF_STEP({size});", generated)
                self.assertIn(
                    f"for (_i = 0; _i < _c; _i++) MEM{size * 8}(_e + _i*_st) = _v;",
                    generated)
                self.assertIn("edi = _e + _c * _st;", generated)
                self.assertIn("ecx = 0;", generated)


if __name__ == "__main__":
    unittest.main()
