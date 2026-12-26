"""Translation coverage: gap finding and the gap classifier.

  pytest tools/translation_coverage
"""

import struct

import capstone
import pytest

from tools import translation_coverage as tc

CS = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)


def ctx(**kw):
    base = {"strings": set(), "in_image": lambda v: 0x11000 <= v < 0x400000,
            "ghidra": set(), "data_refs": set()}
    base.update(kw)
    return base


def test_merge_and_gaps():
    iv = tc.merge([(10, 20), (15, 30), (40, 50)])
    assert iv == [[10, 30], [40, 50]]
    assert tc.gaps(0, 60, iv) == [(0, 10), (30, 40), (50, 60)]
    assert tc.gaps(10, 30, iv) == []


def test_strip_padding():
    assert tc.strip_padding(b"\xcc\xcc\x55\xc3\x90", 0x100) == (0x102, 0x104)
    assert tc.strip_padding(b"\xcc\x00\x90", 0x100) is None


def test_code_gap():
    # push ebp; mov ebp, esp; xor eax, eax; pop ebp; ret
    raw = b"\x55\x8b\xec\x33\xc0\x5d\xc3"
    kind, method, detail = tc.classify(CS, 0x20000, raw, ctx())
    assert kind == "code" and method.startswith("linear sweep") and "prologue" in method
    assert detail.startswith("5 insns")


def test_call_ending_is_code():
    # push 1; push 2; push 3; call rel32 (a noreturn error)
    raw = b"\x6a\x01\x6a\x02\x6a\x03\xe8\x00\x00\x00\x00"
    assert tc.classify(CS, 0x20000, raw, ctx())[0] == "code"


def test_switch_tables_are_data():
    table = b"".join(struct.pack("<I", 0x20000 + 16 * i) for i in range(6))
    index = bytes([0, 1, 2, 3, 4, 5, 5, 5, 5, 5, 0, 1])
    assert tc.classify(CS, 0x20001, b"\x8b" + table, ctx())[0] == "data"
    assert tc.classify(CS, 0x20000, table + index, ctx())[0] == "data"


def test_string_is_data():
    assert tc.classify(CS, 0x20000, b"read error\0", ctx()) == ("data", "string", "")


def test_data_opcode_is_not_code():
    # aaa; daa; ret: bytes data decodes to, never compiler output.
    kind, _, why = tc.classify(CS, 0x20000, b"\x37\x27\xc3", ctx())
    assert kind != "code" and "data opcode" in why


@pytest.mark.parametrize("raw", [b"\x55\x8b\xec\x33\xc0", b"\x55\x8b\xec\x0f\xff"])
def test_no_terminator_is_not_code(raw):
    assert tc.classify(CS, 0x20000, raw, ctx())[0] != "code"


def test_seeds_for_code_only():
    regions = [
        {"start": "0x00020000", "section": ".text", "kind": "code", "method": "linear sweep", "detail": "5 insns"},
        {"start": "0x00020100", "section": ".text", "kind": "data", "method": "string", "detail": ""},
    ]
    got = tc.seeds_for(regions, "REF-1")
    assert [s["start"] for s in got] == ["0x00020000"] and "REF-1" in got[0]["source"]


def test_leading_fillers_are_padding():
    assert tc.strip_padding(b"\x8b\xff\x8d\x49\x00\x33\xc0\xc3", 0x100) == (0x105, 0x108)
    assert tc.strip_padding(b"\x8d\xa4\x24\x00\x00\x00\x00\x8d\x9b\x00\x00\x00\x00\xc3", 0) == (13, 14)
    # A hot-patchable entry keeps its mov edi, edi.
    assert tc.strip_padding(b"\x8b\xff\x55\x8b\xec\xc3", 0x100) == (0x100, 0x106)


def test_jump_table_after_filler_is_data():
    # BLiNX 2 0x000AEC0E: mov edi, edi, then four case addresses inside the
    # function before; the last one's zero high byte strips as padding.
    gap = bytes.fromhex("8bffc2df0a006beb0a0080eb0a00e3eb0a00cccc")
    st = tc.strip_padding(gap, 0xAEC0E)
    assert st == (0xAEC10, 0xAEC1F)
    raw, tail = gap[2:st[1] - 0xAEC0E], gap[st[1] - 0xAEC0E:]
    assert tc.classify(CS, st[0], raw, ctx(), tail, (0xADF80, 0xAEC0E))[0] == "data"
    # Without the previous function, the realigned dwords still read as a
    # pointer table.
    assert tc.classify(CS, st[0], raw, ctx(), tail)[0] == "data"


def test_back_table():
    t = struct.pack("<3I", 0x1010, 0x1020, 0x1030)
    assert tc.back_table(t, 0x1000, 0x1100)
    assert not tc.back_table(t, 0x2000, 0x2100)
    assert not tc.back_table(t[:4] + b"\x55\x8b\xec\xc3" * 4, 0x1000, 0x1100)


def test_translated_span_ends_at_terminator():
    # xor eax, eax; ret | push ebp; mov ebp, esp; pop ebp; ret
    raw = b"\x33\xc0\xc3\x55\x8b\xec\x5d\xc3"
    spans = tc.translated_spans(CS, 0x100, raw, [0x100])
    assert spans == [(0x100, 0x103, True), (0x103, 0x108, False)]
    assert tc.translated_spans(CS, 0x100, raw, [0x103]) == [(0x100, 0x103, False), (0x103, 0x108, True)]
    assert tc.translated_spans(CS, 0x100, raw, []) == [(0x100, 0x108, False)]


def test_unimpl_per_function(tmp_path):
    (tmp_path / "recomp_0000.c").write_text(
        "void sub_00010000(void) {\n"
        '    RECOMP_UNIMPL("outsb", 0x10002u);\n'
        '    RECOMP_UNIMPL("arpl", 0x10004u);\n'
        "}\n"
        "void sub_00010100(void) {\n"
        '    RECOMP_UNIMPL("enter 8, 0", 0x10100u);\n'
        "}\n")
    (tmp_path / "recomp_dispatch.c").write_text(
        "{ 0x00010000u, (recomp_func_t)sub_00010000 },\n{ 0x00010100u, (recomp_func_t)sub_00010100 },\n")
    dispatch, defs, unimpl, _labels, per = tc.gen_index(str(tmp_path))
    assert per["sub_00010000"] == {"outsb": 1, "arpl": 1}
    assert per["sub_00010100"] == {"enter": 1}
    assert any(mn in tc.DATA_MNEMONICS for mn in per["sub_00010000"])
    assert not any(mn in tc.DATA_MNEMONICS for mn in per["sub_00010100"])


def test_seed_source_says_no_static_caller():
    got = tc.seeds_for([{"start": "0x1", "section": ".text", "kind": "code", "method": "m", "detail": "d"}])
    assert "no static caller" in got[0]["source"] and "never runs" not in got[0]["source"]


# ── typed data and the residue ───────────────────────────────

IMG = lambda v: 0x11000 <= v < 0x400000  # noqa: E731


def kinds(raw, a=0x20000, **kw):
    return [(s - a, e - a, k) for s, e, k in tc.segment(raw, a, IMG, **kw)]


def test_segment_switch_tables():
    # Four case addresses into code, then the index bytes below 4.
    ptrs = struct.pack("<4I", 0x20100, 0x20120, 0x20140, 0x20160)
    idx = bytes([0, 1, 1, 2, 3, 3, 3, 0])
    got = kinds(ptrs + idx, in_code=lambda v: 0x20000 <= v < 0x30000)
    assert got == [(0, 16, "code pointer table"), (16, 24, "switch index table")]


def test_segment_function_pointers_and_floats():
    vt = struct.pack("<3I", 0x20100, 0x20200, 0x20300)
    fl = struct.pack("<4f", 1.0, -0.5, 3.25, 100.0)
    got = kinds(vt + fl, func_starts=frozenset((0x20100, 0x20200, 0x20300)))
    assert got == [(0, 12, "function pointer table"), (12, 28, "float table")]


def test_dword_tables_start_aligned():
    # Off alignment a pointer table's bytes read as floats: not taken.
    ptrs = struct.pack("<4I", 0x431FD, 0x434A2, 0x43712, 0x434F1)
    got = kinds(b"\x07\x07" + ptrs, a=0x2000E)
    assert (2, 18, "pointer table") in got
    assert all(k != "float table" for _, _, k in got)


def test_segment_strings_fill_and_small_tables():
    raw = b"read error\0\0" + "abcd".encode("utf-16-le") + b"\0\0" + b"\xcc" * 4
    got = kinds(raw)
    assert got == [(0, 12, "string"), (12, 22, "UTF-16 string"), (22, 26, "fill")]
    ints = struct.pack("<4I", 1, 2, 0xFFFFFFFF, 300)
    assert kinds(ints) == [(0, 16, "integer table")]
    half = struct.pack("<8H", 1000, 2000, 3000, 4000, 5000, 6000, 7000, 8000)
    assert kinds(half) == [(0, 16, "16-bit table")]
    # BLiNX 1 0x0014165E, a D3D flag table.
    assert kinds(bytes.fromhex("001111116161515162625252")) == [(0, 12, "byte table")]


def test_segment_doubles_and_mixed_numbers():
    # BLiNX 1 0x00162888: the C runtime's double constants.
    dbl = struct.pack("<3d", 1.3870, 1.3196, 1.0)
    assert kinds(dbl) == [(0, 24, "double table")]
    # A struct array of floats and small integers (DirectSound parameters).
    mixed = struct.pack("<fIfIf", 1.49, 0xFFFFF5D6, 0.83, 200, 0.011)
    assert kinds(mixed) == [(0, 20, "float and integer table")]


def test_segment_crc32_table():
    raw = b"".join(struct.pack("<I", v) for v in sorted(tc.CRC32_TABLE)[100:110])
    assert kinds(raw) == [(0, 40, "CRC-32 table")]


def test_typed_pieces_short_fields_and_residue():
    fl = struct.pack("<4f", 1.0, 2.0, 3.0, 4.0)
    got = tc.typed_pieces(fl + b"\x9e\xb8\x02\xf8" + fl, 0x20000, IMG)
    assert [g[2:] for g in got] == [("data", "float table"), ("data", "short fields"), ("data", "float table")]
    noise = bytes(range(0x80, 0xC0))
    got = tc.typed_pieces(noise, 0x20000, IMG)
    assert got[0][2] == "unknown" and "high-entropy" in got[0][3]


def test_crt_helper_ending_in_stripped_zero_is_code():
    # BLiNX 2 0x002D5D1A: ... pop ebp; ret 4, whose 00 strips as padding.
    raw = bytes.fromhex("558b4c24088b298b411c508b411850e84c00000083c4085dc204")
    tail = bytes.fromhex("00cccccc")
    assert tc.classify(CS, 0x2D5D1A, raw, ctx(), tail)[0] == "code"
    assert tc.classify(CS, 0x2D5D1A, raw, ctx())[0] != "code"


def test_fall_into_next_function_is_code():
    raw = b"\x33\xc0\x8a\x44\x24\x08"  # xor eax, eax; mov al, [esp+8]
    assert tc.classify(CS, 0x12E000, raw, ctx())[0] != "code"
    assert tc.classify(CS, 0x12E000, raw, ctx(func_starts=frozenset((0x12E006,))))[0] == "code"


def test_lea_esp_filler_is_padding():
    assert tc.strip_padding(b"\x8d\x64\x24\x00\x33\xc0\xc3", 0x100) == (0x104, 0x107)


def test_not_function_starts_and_ghidra(tmp_path):
    p = tmp_path / "seeds.json"
    p.write_text('[{"start": "0x00330162", "not_function": true}, {"start": "0x00010000"}]')
    assert tc.not_function_starts([str(p)]) == {0x330162}
    g = tmp_path / "symbols.json"
    g.write_text('[{"address": "0x00020010", "name": "DAT_00020010"}, '
                 '{"address": "0x00020020", "name": "s_hello_00020020"}, '
                 '{"address": "0x00000001", "name": "EXT_FUN", "namespace": "<EXTERNAL>"}]')
    labels = tc.ghidra_labels(str(g))
    assert set(labels) == {0x20010, 0x20020}
    assert tc.ghidra_says(labels, sorted(labels), 0x20000, 0x20030) in ("DAT 1, s 1", "s 1, DAT 1")


def test_xrefs_any_alignment():
    raw = b"\x00" * 3 + struct.pack("<I", 0x20044) + b"\x00" * 5
    assert tc.xrefs([(".data", 0x500000, len(raw), raw)], 0x20040, 0x20050) == [".data+0x3"]
    assert tc.xrefs([(".data", 0x500000, len(raw), raw)], 0x20050, 0x20060) == []


def test_entry_whose_call_runs_into_the_next_function():
    # BLiNX 2 0x002D64F8: lea edx, [esp+4]; call (rel32 ends 00 00, stripped
    # as padding), then sub_002D6501.
    raw = bytes.fromhex("8d542404e88442")
    c = ctx(func_starts=frozenset((0x2D6501,)))
    assert tc.classify(CS, 0x2D64F8, raw, c, b"\x00\x00")[0] == "code"



# ── code is not data, entries are not labels (review) ──────────

X87_TAILS = bytes.fromhex("ddd8ddd8d9eec3ddd8ddd8d9e8c3")  # fstp; fstp; fldz; ret, twice
ORDINARY = bytes.fromhex("558bec83ec08538b5d0856578b7d0c33f6")  # a frame prologue and body


@pytest.mark.parametrize("raw", [X87_TAILS, ORDINARY, bytes.fromhex("8b4424048b4c240803c1c3")])
def test_code_bytes_are_no_data(raw):
    assert all(k is None for _, _, k in tc.segment(raw, 0x20000, IMG))
    assert all(p[2] == "unknown" for p in tc.typed_pieces(raw, 0x20000, IMG))


def test_x87_entry_is_code():
    assert tc.classify(CS, 0x2DA626, bytes.fromhex("ddd8ddd8d9eec3"), ctx())[0] == "code"


def test_entry_boundaries_skip_branch_targets():
    # e1: je e1_tail; ret | e1_tail: xor eax, eax; ret | e2: xor eax, eax; ret
    raw = bytes.fromhex("7401c3" "33c0c3" "33c0c3")
    assert tc.entry_boundaries(CS, raw, 0x100) == [0x100, 0x106]
    # Without the branch, every ret starts an entry.
    raw = bytes.fromhex("90c3" "33c0c3" "33c0c3")
    assert tc.entry_boundaries(CS, raw, 0x100) == [0x100, 0x102, 0x105]


def test_filler_between_tables_is_fill():
    # BLiNX 2 0x000895E6: a switch's case table and index bytes, mov edi,
    # edi, then the next switch's case table.
    cases = struct.pack("<8I", *[0x88D00 + 16 * k for k in range(8)])
    index = bytes([1, 2, 2, 2, 2, 7, 7, 7, 3, 3, 4, 7, 5, 6])
    table = struct.pack("<4I", 0x88CA4, 0x88CB0, 0x88CBC, 0x88CC8)
    got = kinds(cases + index + b"\x8b\xff" + table, a=0x895B8)
    assert got == [(0, 32, "pointer table"), (32, 46, "switch index table"), (46, 48, "fill"),
                   (48, 64, "pointer table")]


def test_library_blocks(tmp_path):
    p = tmp_path / "x.toml"
    p.write_text('[[symbol]]\naddr = 0x00020100\nname = "xapi_a"\nkind = "function"\n\n'
                 '[[symbol]]\naddr = 0x00020400\nname = "xapi_b"\nkind = "function"\n\n'
                 '[[symbol]]\naddr = 0x00031000\nname = "d3d8_c"\nkind = "function"\n\n'
                 '[[symbol]]\naddr = 0x00020200\nname = "d3d8_g"\nkind = "global"\n')
    vas = tc.library_functions([str(p)])
    assert vas == {0x20100, 0x20400, 0x31000}
    code = [(".text", 0x10000, 0x20000), ("D3D", 0x30000, 0x2000), ("GAME", 0x40000, 0x100)]
    spans = {0x20400: (0x20400, 0x20480)}
    assert tc.library_blocks(code, spans, vas) == [
        (".text", 0x20100, 0x20480, 2), ("D3D", 0x30000, 0x32000, 1)]
    # Other functions between two library ones: a few are bridged (the
    # library's statics), more split the .text block (the game's code).
    spans[0x20300] = (0x20300, 0x20380)
    assert tc.library_blocks(code, spans, vas)[0] == (".text", 0x20100, 0x20480, 2)
    assert tc.library_blocks(code, spans, vas, bridge=0)[:2] == [
        (".text", 0x20100, 0x20101, 1), (".text", 0x20400, 0x20480, 1)]
    assert tc.residue_guess({"library": "XDK block .text", "detail": ""}).startswith("XDK library")
