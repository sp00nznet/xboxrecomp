"""--extra-sections NAME takes every section of that name.

Section names are not unique in an XBE. Bink places its YUY2 blitters in four
sections that are all called BINKYUY2, and the loader's name lookup kept only
one of them. With --text-only --extra-sections BINKYUY2 the other three were
never swept: a function there was decoded only as far as its first terminator,
its own branch targets became stubs that return without running, and the
caller came back with its stack 60 bytes off -- Forza Motorsport's attract
video then crashed on callee-saved registers restored from the wrong slots.

Run: python3 tools/disasm/test_duplicate_section_names.py
"""

import contextlib
import io
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.disasm import Disassembler  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402


def _section(name, va, size=0x40, raw_size=None):
    return SectionInfo(name=name, virtual_addr=va, virtual_size=size,
                       raw_addr=0, raw_size=size if raw_size is None else raw_size,
                       writable=False, executable=True, flags="")


def _image(sections):
    return BinaryImage(filepath="synthetic.xbe", raw_data=b"",
                       base_address=0x10000, image_size=0x100000,
                       entry_point=0x11000, kernel_thunk_addr=0,
                       sections=sections)


def _targets(sections, extra):
    d = Disassembler("synthetic.xbe", text_only=True, extra_sections=extra)
    d.image = _image(sections)
    with contextlib.redirect_stdout(io.StringIO()) as out:
        picked = d._get_target_sections()
    return [s.virtual_addr for s in picked], out.getvalue()


class DuplicateSectionNames(unittest.TestCase):

    SECTIONS = [_section(".text", 0x11000),
                _section("BLIT", 0x20000),
                _section("BLIT", 0x20100),
                _section("OTHER", 0x20200),
                _section("BLIT", 0x20300)]

    def test_lookup_returns_every_section_of_a_name(self):
        image = _image(self.SECTIONS)
        self.assertEqual([s.virtual_addr for s in image.get_sections("BLIT")],
                         [0x20000, 0x20100, 0x20300])
        self.assertEqual(image.get_sections("NONE"), [])

    def test_extra_sections_adds_all_of_them(self):
        picked, _ = _targets(self.SECTIONS, ["BLIT"])
        self.assertEqual(picked, [0x11000, 0x20000, 0x20100, 0x20300])

    def test_no_section_is_added_twice(self):
        picked, _ = _targets(self.SECTIONS, ["BLIT", "BLIT", ".text"])
        self.assertEqual(picked, [0x11000, 0x20000, 0x20100, 0x20300])

    def test_a_section_without_file_bytes_is_still_skipped(self):
        sections = self.SECTIONS[:2] + [_section("BLIT", 0x20100, raw_size=0)]
        picked, out = _targets(sections, ["BLIT"])
        self.assertEqual(picked, [0x11000, 0x20000])
        self.assertIn("0x00020100 has no raw data", out)

    def test_an_unknown_name_still_warns(self):
        picked, out = _targets(self.SECTIONS, ["NONE"])
        self.assertEqual(picked, [0x11000])
        self.assertIn("extra section 'NONE' not found", out)


if __name__ == "__main__":
    unittest.main()
