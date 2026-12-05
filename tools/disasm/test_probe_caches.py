"""The tail probes' caches: answers come back unchanged, built once."""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.functions import _Proven  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402

VA = 0x00011000


def _image(code, virtual_size=None):
    sec = SectionInfo(name=".text", virtual_addr=VA,
                      virtual_size=virtual_size or len(code),
                      raw_addr=0, raw_size=len(code), writable=False,
                      executable=True, flags="")
    img = BinaryImage(filepath="", raw_data=code, base_address=VA,
                      image_size=len(code), entry_point=VA,
                      kernel_thunk_addr=0, sections=[sec])
    return img, sec


def test_section_data_is_built_once():
    img, sec = _image(b"\x90\xc3", virtual_size=0x20)
    first = img.get_section_data(sec)
    assert img.get_section_data(sec) is first
    assert first[:2] == b"\x90\xc3" and len(first) > 2


def test_block_tail_jump_decodes_a_block_once():
    img, _ = _image(b"\x90\xeb\xfd")                    # nop; jmp VA
    engine = DisasmEngine(img)
    calls = []
    inner = engine._block_tail_jump
    engine._block_tail_jump = lambda *a: calls.append(a) or inner(*a)
    assert engine.block_tail_jump(VA) == VA
    assert engine.block_tail_jump(VA) == VA
    assert len(calls) == 1
    # Another limit is another question.
    assert engine.block_tail_jump(VA, max_insns=1) is None
    assert len(calls) == 2


def test_proven_sees_known_and_added_entries():
    functions, aliases = {0x100: None}, {0x200: None}
    proven = _Proven(functions, aliases)
    assert 0x100 in proven and 0x200 in proven and 0x300 not in proven
    proven.add(0x300)
    assert 0x300 in proven
    assert 0x300 not in functions and 0x300 not in aliases
    # A view, not a copy: a function found later is seen too.
    functions[0x400] = None
    assert 0x400 in proven
