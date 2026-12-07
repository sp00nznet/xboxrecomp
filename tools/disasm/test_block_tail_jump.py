"""block_tail_jump: a direct jmp names its target; anything else names none."""

import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.engine import DisasmEngine  # noqa: E402
from tools.disasm.loader import BinaryImage, SectionInfo  # noqa: E402

VA = 0x00011000


def _tail(code, max_insns=256):
    sec = SectionInfo(name=".text", virtual_addr=VA, virtual_size=len(code),
                      raw_addr=0, raw_size=len(code), writable=False,
                      executable=True, flags="")
    img = BinaryImage(filepath="", raw_data=code, base_address=VA,
                      image_size=len(code), entry_point=VA,
                      kernel_thunk_addr=0, sections=[sec])
    return DisasmEngine(img).block_tail_jump(VA, max_insns=max_insns)


def test_near_jmp_names_its_target():
    # push ebp; jmp rel32
    code = b"\x55\xe9" + struct.pack("<i", 0x100)
    assert _tail(code) == VA + 6 + 0x100


def test_short_jmp_backwards_names_its_target():
    # nop; nop; jmp -4
    assert _tail(b"\x90\x90\xeb\xfc") == VA


def test_indirect_jmp_names_nothing():
    assert _tail(b"\x90\xff\xe0") is None                       # jmp eax
    assert _tail(b"\x90\xff\x25" + struct.pack("<I", VA)) is None  # jmp [VA]


def test_ret_block_names_nothing():
    assert _tail(b"\x90\xc3\xeb\x00") is None


def test_jmp_past_the_limit_names_nothing():
    code = b"\x90\x90\x90\xeb\x00"
    assert _tail(code, max_insns=3) is None
    assert _tail(code, max_insns=4) == VA + 5
