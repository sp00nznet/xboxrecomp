"""Function starts the seed lists used to carry, one shape per test.

Each was a seed in some game's config/seed_functions.json because discovery
stopped one step short. The layouts are cut down to the bytes the
rule reads; the comments name the game function each one stands for.
"""
import struct

from tools.disasm.engine import DisasmEngine
from tools.disasm.functions import FunctionDetector
from tools.disasm.labels import LabelManager
from tools.disasm.loader import BinaryImage, SectionInfo

BASE = 0x10000


def _pad(body, to):
    assert len(body) <= to
    return body + b"\xcc" * (to - len(body))


def _detector(code, data=b""):
    text = SectionInfo('.text', BASE, len(code), 0, len(code), False, True, '')
    sections = [text]
    if data:
        sections.append(SectionInfo('.data', BASE + 0x1000, len(data), 0x1000,
                                    len(data), True, False, ''))
        code = _pad(code, 0x1000) + data
    image = BinaryImage('synthetic', code, 0, 0x20000, BASE, 0, sections)
    engine = DisasmEngine(image)
    engine.linear_sweep(text)
    detector = FunctionDetector(engine, image, None, LabelManager())
    detector._pass_known_addresses()
    detector._pass_call_targets([text])
    detector._build_functions([text])
    return detector, text


def _imm_pass(detector, text):
    # The pass adds candidates; the caller rebuilds, as analyze does.
    if detector._pass_imm_ref_targets([text]):
        detector._build_functions([text])


def _field_store(handler):
    # mov dword ptr [eax+6Ch], handler
    return b"\xc7\x40\x6c" + struct.pack("<I", handler)


# movzx ecx, byte ptr [eax+60h] ; jmp dword ptr [ecx*4 + BASE+0x1000]: the
# state dispatch of BLiNX 1's 0xB1400, through a table in .data.
DISPATCH = b"\x0f\xb6\x48\x60" + b"\xff\x24\x8d" + struct.pack("<I", BASE + 0x1000)
TABLE = struct.pack("<I", BASE + 0x40) * 4


def test_field_store_handler_closes_through_an_indirect_dispatch():
    code = _pad(_field_store(BASE + 0x20) + b"\xc3", 0x20) + DISPATCH
    detector, text = _detector(code, TABLE)
    _imm_pass(detector, text)
    assert BASE + 0x20 in detector.functions


def test_pushed_immediate_does_not_take_the_indirect_exit():
    # The same body behind `push imm`: an integer argument, not an
    # installed handler, so the unmeasured dispatch stays a refusal.
    code = _pad(b"\x68" + struct.pack("<I", BASE + 0x20) + b"\xc3", 0x20) + DISPATCH
    detector, text = _detector(code, TABLE)
    _imm_pass(detector, text)
    assert BASE + 0x20 not in detector.functions


def test_field_stored_data_is_not_a_handler():
    # Quantum Redshift's .WMADEC stores a float table's address with
    # `mov [esi+418h], 0x16BDD0`. Its bytes decode as `aad; leave; mov edx,
    # imm; jmp ptr [edi]`, a far jump, which no compiled body ends with.
    data = b"\xd5\x0a\xc9\xba" + struct.pack("<I", 0x3F800000) + b"\xff\x2f"
    code = _pad(_field_store(BASE + 0x20) + b"\xc3", 0x20) + data
    detector, text = _detector(code)
    _imm_pass(detector, text)
    assert BASE + 0x20 not in detector.functions


def test_field_stored_handler_needs_an_indexed_dispatch():
    # `jmp [eax+8]` through a field is a vtable-style tail, which a bare
    # data pointer decodes into as easily: only `jmp [reg*4+T]` counts.
    body = b"\x8b\x40\x04" + b"\xff\x60\x08"
    code = _pad(_field_store(BASE + 0x20) + b"\xc3", 0x20) + body
    detector, text = _detector(code)
    _imm_pass(detector, text)
    assert BASE + 0x20 not in detector.functions


def test_field_stored_padding_is_not_a_handler():
    # Quantum Redshift's D3D code stores 0x00040294, an NV2A pushbuffer
    # method header, with `mov [mem], imm`. At 0x40294 sit nops that slide
    # into a thunk `jmp 0x3E8E0` at 0x402A0; no compiled body starts on its
    # own alignment padding.
    thunk = b"\xe9" + struct.pack("<i", 0x60 - 0x35)
    code = _pad(_field_store(BASE + 0x24) + b"\xc3", 0x24) + b"\x90" * 12 + thunk
    code = _pad(code, 0x60) + DISPATCH
    detector, text = _detector(code, TABLE)
    _imm_pass(detector, text)
    assert BASE + 0x24 not in detector.functions


def test_jump_to_the_trap_before_a_function_is_an_exit():
    # BLiNX 1 0x5E540: `test; je; jmp 0x5AB30`, the int3 in front of the
    # function at 0x5AB31, on a path the game never takes.
    #   +0x00 the entry: installs the handler, calls +0x11
    #   +0x10 int3, +0x11 ret
    #   +0x40 handler: test eax, eax ; je ret ; jmp +0x10 ; ret ...dispatch
    entry = _field_store(BASE + 0x40) + b"\xe8" + struct.pack("<i", 0x11 - 0x0C) + b"\xc3"
    code = _pad(entry, 0x11) + b"\xc3"
    handler = b"\x85\xc0\x74\x05" + b"\xe9" + struct.pack("<i", 0x10 - 0x49) + DISPATCH
    code = _pad(code, 0x40) + handler
    detector, text = _detector(code, TABLE)
    assert BASE + 0x11 in detector.functions
    _imm_pass(detector, text)
    assert BASE + 0x40 in detector.functions


def test_table_target_out_of_phase_with_the_sweep_is_realigned():
    # BLiNX 2 0x366CBC, an XPP class-driver method: a table word in the code
    # section names it, and the sweep decoded `cmp al, 55h` from the byte
    # before, so no instruction starts at the target.
    #   +0x00 ret (entry)   +0x10 table word -> +0x21
    #   +0x20 3C | 55 8B EC 5D C3   (stray byte, then push ebp ... ret)
    code = _pad(b"\xc3", 0x10) + struct.pack("<I", BASE + 0x21)
    code = _pad(code, 0x20) + b"\x3c\x55\x8b\xec\x5d\xc3"
    detector, text = _detector(code)
    assert detector.engine.instruction_covering(BASE + 0x21).address == BASE + 0x20
    detector._pass_data_ptr_targets([text])
    assert BASE + 0x21 in detector._alias_entries


def test_table_target_that_falls_into_the_next_function_shares_its_body():
    # The CRT x87 helpers (BLiNX 2 0x2DA624, Quantum Redshift 0xFFFA0): one
    # table entry is `fstp st(0)` running into `fstp st(0); fldz; ret`, a
    # function the other helpers jump to.
    #   +0x00 call +0x30 ; ret   +0x10 table word -> +0x2E
    #   +0x2E fstp st(0)   +0x30 fstp st(0) ; fldz ; ret
    code = _pad(b"\xe8" + struct.pack("<i", 0x30 - 5) + b"\xc3", 0x10)
    code = _pad(code + struct.pack("<I", BASE + 0x2E), 0x2E)
    code += b"\xdd\xd8" + b"\xdd\xd8\xd9\xee\xc3"
    detector, text = _detector(code)
    assert BASE + 0x30 in detector.functions
    detector._pass_data_ptr_targets([text])
    assert detector._alias_entries.get(BASE + 0x2E) == BASE + 0x35


def test_out_of_phase_target_without_a_prologue_is_not_realigned():
    # The same layout as above, but `xor eax, eax; ret` behind the stray
    # byte: a table word alone does not overrule the sweep.
    code = _pad(b"\xc3", 0x10) + struct.pack("<I", BASE + 0x21)
    code = _pad(code, 0x20) + b"\x3c\x33\xc0\xc3"
    detector, text = _detector(code)
    detector._pass_data_ptr_targets([text])
    assert BASE + 0x21 not in detector._alias_entries
    assert detector.engine.instruction_covering(BASE + 0x21).address == BASE + 0x20


def test_table_target_that_overshoots_the_next_start_is_not_an_alias():
    # The straight line from the word's target steps over the next start
    # (`mov ah, 1; test al, 0DDh` ends a byte into `fstp st(0)`): it does
    # not share that body.
    code = _pad(b"\xe8" + struct.pack("<i", 0x30 - 5) + b"\xc3", 0x10)
    code = _pad(code + struct.pack("<I", BASE + 0x2D), 0x2D)
    code += b"\xb4\x01\xa8" + b"\xdd\xd8\xd9\xee\xc3"
    detector, text = _detector(code)
    assert BASE + 0x30 in detector.functions
    detector._pass_data_ptr_targets([text])
    assert BASE + 0x2D not in detector._alias_entries


def test_address_taken_neighbour_after_a_no_return_call_is_not_claimed():
    # BLiNX 1 0xF9820, 0xF9860: two thread entries pushed as immediates. The
    # first ends `call ExitThread; int3; nop...`, and claiming its body by
    # descent alone walked on into the second.
    #   +0x00 push +0x20 ; push +0x30 ; call +0x40 ; ret
    #   +0x20 call +0x40 ; int3 ; nop...   +0x30 ret   +0x40 ret
    entry = (b"\x68" + struct.pack("<I", BASE + 0x20)
             + b"\x68" + struct.pack("<I", BASE + 0x30)
             + b"\xe8" + struct.pack("<i", 0x40 - 0x0F) + b"\xc3")
    code = _pad(entry, 0x20) + b"\xe8" + struct.pack("<i", 0x40 - 0x25) + b"\xcc"
    code = code + b"\x90" * (0x30 - len(code)) + b"\xc3"
    code = _pad(code, 0x40) + b"\xc3"
    detector, text = _detector(code)
    _imm_pass(detector, text)
    assert {BASE + 0x20, BASE + 0x30} <= set(detector.functions)
    assert detector.functions[BASE + 0x20].end == BASE + 0x25


def test_word_in_a_switch_arm_of_the_code_behind_a_table_is_not_an_alias():
    # Breakdown 0xD0FB0, behind 0xD0AE0's switch table: `call 0x101BA0` at
    # 0xD10BF, in one of its own switch arms, puts 0x00030ADC at 0xD10C0,
    # and that word made an alias inside 0x30AC0.
    #   +0x00 jmp [eax*4 + T1] ; ret   +0x10 T1 -> +0x07
    #   +0x1C push ebp ; mov ebp, esp ; jmp [eax*4 + T2]
    #   +0x26 call +0x60 ; ret   +0x2C nop x3 ; cmp eax, BASE+0x64 ; pop ebp ; ret
    #   +0x40 T2 -> +0x26, +0x2C   +0x60 push ebp ; mov ebp, esp ; pop ebp ; xor eax, eax ; ret
    code = _pad(b"\xff\x24\x85" + struct.pack("<I", BASE + 0x10) + b"\xc3", 0x10)
    code += struct.pack("<I", BASE + 0x07) * 3
    code += b"\x55\x8b\xec\xff\x24\x85" + struct.pack("<I", BASE + 0x40)
    code += b"\xe8" + struct.pack("<i", 0x60 - 0x2B) + b"\xc3"
    code += b"\x90\x90\x90\x3d" + struct.pack("<I", BASE + 0x64) + b"\x5d\xc3"
    code = _pad(code, 0x40) + struct.pack("<III", BASE + 0x26, BASE + 0x2C, BASE + 0x2C)
    code = _pad(code, 0x60) + b"\x55\x8b\xec\x5d\x33\xc0\xc3"
    code = _pad(code, 0x70) + b"\xe8" + struct.pack("<i", -0x75) + b"\xc3"
    detector, text = _detector(code)
    detector.engine.resync_jump_tables()
    detector._build_functions([text])
    assert {BASE, BASE + 0x60} <= set(detector.functions)
    detector._pass_data_ptr_targets([text])
    assert BASE + 0x64 not in detector._alias_entries
