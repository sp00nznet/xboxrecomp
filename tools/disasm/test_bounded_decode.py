"""
Self-check for iter_disasm: decode only as far as the caller reads.

Run: py -3 tools/disasm/test_bounded_decode.py

Capstone's Cs.disasm(code, address) with no count decodes all of `code`, up
to the first byte that does not decode, before it yields the first
instruction. The function passes probe thousands of addresses that way, each
handed the rest of its section, and stop after a handful of instructions.
iter_disasm decodes in bounded batches instead, and these checks hold
it to yielding exactly the stream the unbounded call yields -- across batch
boundaries, at the end of the data, and at a byte that does not decode --
and hold the probes to asking Capstone for little more than they read.
"""

import os
import random
import sys
from pathlib import Path
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from capstone import Cs, CS_ARCH_X86, CS_MODE_32  # noqa: E402

from tools.disasm.cache import AnalysisCache  # noqa: E402
from tools.disasm.test_decode_at import _engine, BASE  # noqa: E402
from tools.recomp.config import MAX_INSN_LEN  # noqa: E402
from tools.recomp.disasm import Disassembler, iter_disasm  # noqa: E402


# One of each length the stream needs, the relative branches included: their
# op_str is the target, so it is only right if every batch starts at the
# address the previous one ended on.
PALETTE = [
    "90",                                   # nop
    "50",                                   # push eax
    "33c0",                                 # xor eax, eax
    "eb02",                                 # jmp $+4
    "7410",                                 # je $+0x12
    "8b4508",                               # mov eax, [ebp+8]
    "b878563412",                           # mov eax, 0x12345678
    "e800000000",                           # call $+5
    "8184c87856341278563412",               # add [eax+ecx*8+N], imm32
    "f0262626" "8184c87856341278563412",    # the same, locked: 15 bytes
    "26" * 14 + "90",                       # nop under 14 prefixes: 15 bytes
]
LONGEST = bytes.fromhex(PALETTE[-1])
# Does not decode in 32-bit mode.
INVALID = bytes.fromhex("0f04")
# Sixteen bytes of prefixed nop: one past the longest x86 instruction, so
# Capstone refuses it however much follows.
OVERLONG = bytes.fromhex("26" * 15 + "90")


def _cs():
    cs = Cs(CS_ARCH_X86, CS_MODE_32)
    cs.detail = True
    return cs


def _key(insn):
    # The detail fields too: every caller reads operands and groups.
    return (insn.address, insn.size, bytes(insn.bytes), insn.mnemonic,
            insn.op_str, tuple(insn.groups),
            tuple(op.type for op in insn.operands))


def _keys(insns):
    return [_key(i) for i in insns]


def _mixed(n, seed=0):
    rng = random.Random(seed)
    return b"".join(bytes.fromhex(rng.choice(PALETTE)) for _ in range(n))


def _same(code, start=0, end=None, batches=(1, 2, 3, 7, 32)):
    cs = _cs()
    expect = _keys(cs.disasm(code[start:end], BASE + start))
    for batch in batches:
        got = _keys(iter_disasm(cs, code, BASE + start, start, end,
                                batch=batch))
        assert got == expect, (start, end, batch, len(got), len(expect))
    return expect


def test_same_stream_across_batch_boundaries():
    code = _mixed(300)
    assert len(_same(code)) == 300
    # Starts inside an instruction decode a different, misaligned stream --
    # what the probes see at an address that is not really code.
    for start in range(16):
        _same(code, start)
    for start, end in ((0, 7), (3, 64), (5, 600), (100, len(code) - 1)):
        _same(code, start, end)


def test_longest_instructions_fill_every_window():
    # Nothing to spare: each batch's instructions are all as long as they
    # can be, so the window is as full as it ever gets.
    for batch in (1, 2, 32):
        code = LONGEST * (batch * 3)
        assert len(_same(code, batches=(batch,))) == batch * 3


def test_stops_where_the_unbounded_decode_stops():
    # The undecodable bytes land before, on and after each batch boundary.
    for bad in (INVALID, OVERLONG):
        for batch in (1, 4, 32):
            for valid in range(0, 3 * batch + 2):
                code = _mixed(valid, seed=valid) + bad + _mixed(40, seed=1)
                assert len(_same(code, batches=(batch,))) == valid


def test_end_of_data():
    cs = _cs()
    assert list(iter_disasm(cs, b"", BASE)) == []
    assert list(iter_disasm(cs, b"\x90\x90", BASE, 2)) == []
    # A whole number of batches with nothing after them.
    assert len(_same(_mixed(64), batches=(32,))) == 64
    # An instruction cut short by the end of the data, landing at a batch
    # boundary and inside a batch.
    for valid in (31, 32, 33):
        _same(_mixed(valid) + bytes.fromhex("b87856"))
    # An end that cuts an instruction in two.
    code = _mixed(100)
    for end in range(len(code) - 20, len(code)):
        _same(code, 0, end)
    # Negative and oversized bounds slice the way code[start:end] does.
    for start, end in ((-30, None), (0, -5), (0, len(code) + 99)):
        cs = _cs()
        got = _keys(iter_disasm(cs, code, BASE, start, end))
        assert got == _keys(cs.disasm(code[start:end], BASE)), (start, end)


class _CountingCs:
    """Stands in for a Cs and records what each decode was asked for."""

    def __init__(self):
        self._cs = _cs()
        self.calls = []

    def disasm(self, code, address, count=0):
        self.calls.append((len(code), count))
        return self._cs.disasm(code, address, count)

    def __getattr__(self, name):
        return getattr(self._cs, name)


def _assert_bounded(cs, what):
    assert cs.calls, what
    for size, count in cs.calls:
        assert 0 < count and size <= (count + 1) * MAX_INSN_LEN, \
            (what, size, count)
    asked = sum(size for size, _ in cs.calls)
    assert asked < 4096, (what, asked)


# A section far longer than any probe reads: a few real instructions, then
# 64 KB of nops that decode without end.
TAIL = b"\x90" * 0x10000


def _probe_engine(code):
    eng, sec = _engine(BASE, code)
    eng.image.read_bytes_at_va = \
        lambda va, size: sec.data[va - BASE:va - BASE + size]
    eng._cs = _CountingCs()
    return eng


def test_probes_decode_only_what_they_read():
    eng = _probe_engine(b"\xc3" + TAIL)                       # ret
    assert eng.decode_at(BASE) == 1
    _assert_bounded(eng._cs, "decode_at")

    #  push esi / xor eax, eax / pop esi / ret
    eng = _probe_engine(bytes.fromhex("5633c05ec3") + TAIL)
    assert eng.probes_as_function_body(BASE)
    _assert_bounded(eng._cs, "probes_as_function_body")

    eng = _probe_engine(bytes.fromhex("5633c05ec3") + TAIL)
    assert eng.probes_as_returning_body(BASE)
    _assert_bounded(eng._cs, "probes_as_returning_body")


def test_cfg_decoding_decodes_only_what_it_reads():
    #  xor eax, eax / je +1 / inc eax / ret, then the nops
    code = bytes.fromhex("33c0740140c3") + TAIL
    decoder = Disassembler()
    decoder._cs = _CountingCs()
    insns = decoder.disassemble_cfg(code, BASE, BASE + len(code), [BASE])
    assert [i.mnemonic for i in insns] == ["xor", "je", "inc", "ret"]
    _assert_bounded(decoder._cs, "disassemble_cfg")

    # Realigning at a switch arm stops where it rejoins the stream it
    # already has. `b8` swallows the arm at +4 into an immediate; the resync
    # decodes four nops and meets the linear stream at +8.
    code = bytes.fromhex("33c0c3b8") + b"\x90" * 0x2000 + b"\xc3"
    decoder = Disassembler()
    plain = decoder.disassemble_function(code, BASE, BASE + len(code))
    decoder._cs = _CountingCs()
    insns = decoder.disassemble_function(code, BASE, BASE + len(code),
                                         resync=[BASE + 4])
    assert BASE + 4 in {i.address for i in insns}
    assert len(insns) == len(plain) + 3
    # The first call is the whole function, which every caller reads; only
    # the resync after it is a prefix.
    decoder._cs.calls = decoder._cs.calls[1:]
    _assert_bounded(decoder._cs, "disassemble_function resync")


def test_cache_key_covers_the_decoder():
    # The probes decode through tools/recomp/disasm.py, so an edit there must
    # not hand back the functions.json of the previous version.
    before = AnalysisCache._opts_key(False, None, None)
    read = Path.read_bytes
    for name in ("config.py", "disasm.py"):
        def edited(self):
            changed = self.parent.name == "recomp" and self.name == name
            return read(self) + (b"# edited" if changed else b"")
        with mock.patch.object(Path, "read_bytes", edited):
            assert AnalysisCache._opts_key(False, None, None) != before, name


def _run():
    fns = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for fn in fns:
        fn()
        print("  ok  %s" % fn.__name__)
    print("%d checks passed" % len(fns))


if __name__ == "__main__":
    _run()
