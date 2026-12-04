"""
Self-check for function-end detection around out-of-line tails.

Run: py -3 tools/disasm/test_function_end.py

Regression guard for the bug where a forward branch target was stored in
max_addr and then used as an *exclusive* end. The coverage test
`addr + size >= max_addr` reported "covered" while sitting exactly on the
target, so the function ended at the first instruction it was required to
contain.

MSVC emits this shape constantly: a conditional branch forward, a body, an
unconditional `jmp` backwards, then the branch target parked out of line
after it. Halo's get_edge_vertex (0x00107EC0) ended at 0x00107FB8 -- its own
tail -- so the tail was lifted as a separate function and the `jne` to it
became a tail call that returned without running the epilogue, leaking the
whole 28-byte frame on every call. Three calls in and the caller's saved
esi/edi/ebx came back as garbage.
"""

import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

from tools.disasm.functions import FunctionDetector  # noqa: E402


class _Insn:
    def __init__(self, addr, size, mnemonic="mov", target=None,
                 is_ret=False, is_jump=False, is_cond_jump=False,
                 jump_table=None, is_call=False):
        self.address = addr
        self.is_call = is_call
        self.size = size
        self.end_address = addr + size
        self.mnemonic = mnemonic
        self.jump_target = target
        self.jump_table = jump_table
        self.is_ret = is_ret
        self.is_jump = is_jump
        self.is_cond_jump = is_cond_jump
        self.is_branch = is_jump or is_cond_jump


class _Engine:
    def __init__(self, insns, jump_tables=None, entries=None):
        self.by_addr = {i.address: i for i in insns}
        self.jump_tables = jump_tables or {}
        self.entries = entries or {}

    def get_instruction(self, addr):
        return self.by_addr.get(addr)

    def jump_table_entries(self, tbl):
        return self.entries.get(tbl, [])


class _Image:
    """Bytes between the stub instructions: alignment padding."""

    def __init__(self, data=None):
        self.data = data or {}

    def read_bytes_at_va(self, va, size):
        return bytes(self.data.get(va + i, 0xCC) for i in range(size))


def _detector(insns, jump_tables=None, entries=None, data=None):
    det = FunctionDetector.__new__(FunctionDetector)
    det.engine = _Engine(insns, jump_tables, entries)
    det.image = _Image(data)
    return det


# The real shape of Halo get_edge_vertex's tail, addresses preserved.
#   0x107F9F  test dx, dx
#   0x107FA2  jne  0x107FB8      <- forward branch over the epilogue
#   0x107FA4  ...epilogue...
#   0x107FAD  ret
#   0x107FAE  mov ebx, esi
#   0x107FB3  jmp  0x107EE5      <- unconditional, backwards
#   0x107FB8  cmp dx, [edi]      <- the branch target, out of line
#   0x107FC1  ret
TAIL = [
    _Insn(0x107F9F, 3),
    _Insn(0x107FA2, 2, "jne", target=0x107FB8, is_cond_jump=True),
    _Insn(0x107FA4, 9),
    _Insn(0x107FAD, 1, "ret", is_ret=True),
    _Insn(0x107FAE, 5),
    _Insn(0x107FB3, 5, "jmp", target=0x107EE5, is_jump=True),
    _Insn(0x107FB8, 9),
    _Insn(0x107FC1, 1, "ret", is_ret=True),
]


def test_out_of_line_tail_is_included():
    det = _detector(TAIL)
    end = det._find_function_end(0x107F9F, next_func=None, sec_end=0x108100)
    assert end > 0x107FB8, f"function cut off at its own branch target: {end:#x}"
    assert end == 0x107FC2, f"expected end past the tail's ret, got {end:#x}"


def test_plain_function_still_ends_at_ret():
    # No forward branches: the first ret ends it. Guards against the fix
    # running functions together.
    insns = [_Insn(0x1000, 4), _Insn(0x1004, 1, "ret", is_ret=True),
             _Insn(0x1005, 4)]
    det = _detector(insns)
    end = det._find_function_end(0x1000, next_func=None, sec_end=0x2000)
    assert end == 0x1005, f"expected {0x1005:#x}, got {end:#x}"


def test_next_function_still_bounds_the_walk():
    det = _detector(TAIL)
    end = det._find_function_end(0x107F9F, next_func=0x107FB0, sec_end=0x108100)
    assert end <= 0x107FB0, f"walked past the next function: {end:#x}"


def test_embedded_jump_table_is_stepped_over():
    # MSVC's memcpy shape: a switch dispatch, the table inline right after it,
    # then the tail-copy cases and the epilogue. resync_jump_tables() has
    # already removed the instructions the sweep hallucinated over the table,
    # so there is a hole at 0x2010 and the walk must jump it.
    insns = [
        _Insn(0x2000, 3),
        _Insn(0x2003, 7, "jmp", is_jump=True, jump_table=0x2010),
        # 0x2010..0x201F: four table entries, no instructions
        _Insn(0x2020, 4),   # a case body, reached only through the table
        _Insn(0x2024, 1, "pop"),
        _Insn(0x2025, 1, "ret", is_ret=True),
    ]
    det = _detector(insns, jump_tables={0x2010: 0x2020},
                    entries={0x2010: [0x2020, 0x2020, 0x2024, 0x2024]})
    end = det._find_function_end(0x2000, next_func=None, sec_end=0x3000)
    assert end == 0x2026, (
        f"function ended at its own switch table instead of its epilogue: "
        f"{end:#x}")


def test_jump_table_past_next_function_is_ignored():
    # A table recorded beyond the bounds must not drag the function over its
    # neighbour.
    insns = [_Insn(0x2000, 3), _Insn(0x2003, 1, "ret", is_ret=True)]
    det = _detector(insns, jump_tables={0x2100: 0x2200})
    end = det._find_function_end(0x2000, next_func=0x2050, sec_end=0x3000)
    assert end == 0x2004, f"expected {0x2004:#x}, got {end:#x}"


def test_no_return_call_padding_ends_the_body():
    # BLiNX 1 0xF9820: a thread body that ends in `call ExitThread; int3`,
    # then nop padding and the next thread entry, 0xF9860, which nothing
    # calls directly. Walking on took 0xF9860 in as this body's code.
    insns = [
        _Insn(0xF9844, 5, "push"),
        _Insn(0xF9849, 10),
        _Insn(0xF9853, 5, "call", is_call=True),
        _Insn(0xF9858, 1, "int3"),
        _Insn(0xF9859, 1, "nop"),
        _Insn(0xF9860, 5),
        _Insn(0xF9865, 1, "ret", is_ret=True),
    ]
    det = _detector(insns)
    end = det._find_function_end(0xF9844, next_func=None, sec_end=0xFA000)
    assert end == 0xF9858, f"walked past a no-return call: {end:#x}"


def test_pop_between_no_return_call_and_padding_ends_the_body():
    # BLiNX 2 0x5E410, the main loop: `call exit; pop esi; int3`, a
    # register restored after a call the compiler did not know was final.
    insns = [
        _Insn(0x5E500, 5, "push"),
        _Insn(0x5E505, 5, "call", is_call=True),
        _Insn(0x5E50A, 1, "pop"),
        _Insn(0x5E50B, 1, "int3"),
        _Insn(0x5E50C, 4, "nop"),
        _Insn(0x5E510, 5),
        _Insn(0x5E515, 1, "ret", is_ret=True),
    ]
    det = _detector(insns)
    end = det._find_function_end(0x5E500, next_func=None, sec_end=0x5F000)
    assert end == 0x5E50B, f"walked past a no-return call: {end:#x}"


def test_branch_past_no_return_call_keeps_the_rest():
    # The same int3, but a branch earlier in the body lands after it: the
    # code there is this function's, so the walk goes on.
    insns = [
        _Insn(0x3000, 2, "jne", target=0x3008, is_cond_jump=True),
        _Insn(0x3002, 5, "call", is_call=True),
        _Insn(0x3007, 1, "int3"),
        _Insn(0x3008, 3),
        _Insn(0x300B, 1, "ret", is_ret=True),
    ]
    det = _detector(insns)
    end = det._find_function_end(0x3000, next_func=None, sec_end=0x4000)
    assert end == 0x300C, f"expected the branch target kept, got {end:#x}"


def test_table_behind_real_code_is_not_this_jumps():
    # Breakdown 0xB7F90 ends `jmp <tail>; pop esi; ret; nop`, and an
    # unrelated switch table sits behind that. The jmp is not a dispatch
    # through it, so the walk must not step over it into 0xB8000.
    insns = [
        _Insn(0xB7FDE, 2, "jne", target=0xB7FE5, is_cond_jump=True),
        _Insn(0xB7FE0, 5, "jmp", target=0x18C310, is_jump=True),
        _Insn(0xB7FE5, 1, "pop"),
        _Insn(0xB7FE6, 1, "ret", is_ret=True),
        _Insn(0xB7FE7, 1, "nop"),
        _Insn(0xB8000, 3),
        _Insn(0xB8003, 1, "ret", is_ret=True),
    ]
    det = _detector(insns, jump_tables={0xB7FE8: 0xB7FFC},
                    data={0xB7FE5: 0x5E, 0xB7FE6: 0xC3, 0xB7FE7: 0x90})
    end = det._find_function_end(0xB7FDE, next_func=None, sec_end=0xB9000)
    assert end == 0xB7FE7, f"stepped over a table that is not its own: {end:#x}"


def test_table_no_branch_passes_ends_the_body():
    # Breakdown 0x11CA70: a switch whose arms all sit before the dispatch,
    # its table after it, then padding and the next function (0x11CB30).
    insns = [
        _Insn(0x11CB00, 2, "jmp", target=0x11CB08, is_jump=True),
        _Insn(0x11CB02, 3),                     # arm 0
        _Insn(0x11CB05, 1, "ret", is_ret=True),
        _Insn(0x11CB06, 1, "ret", is_ret=True),  # arm 1
        _Insn(0x11CB07, 1, "ret", is_ret=True),
        _Insn(0x11CB08, 3, "cmp"),
        _Insn(0x11CB0B, 2, "ja", target=0x11CB06, is_cond_jump=True),
        _Insn(0x11CB0D, 7, "jmp", is_jump=True, jump_table=0x11CB14),
        # 0x11CB14..0x11CB1C: the table, then the sweep's int3s to 0x11CB30
        *(_Insn(a, 1, "int3") for a in range(0x11CB1C, 0x11CB30)),
        _Insn(0x11CB30, 3),
        _Insn(0x11CB33, 1, "ret", is_ret=True),
    ]
    det = _detector(insns, jump_tables={0x11CB14: 0x11CB1C},
                    entries={0x11CB14: [0x11CB02, 0x11CB06]})
    end = det._find_function_end(0x11CB00, next_func=None, sec_end=0x11D000)
    assert end == 0x11CB1C, f"walked past its own table: {end:#x}"


if __name__ == "__main__":
    failures = 0
    for name, fn in sorted(globals().items()):
        if not name.startswith("test_"):
            continue
        try:
            fn()
            print(f"  ok   {name}")
        except AssertionError as exc:
            failures += 1
            print(f"  FAIL {name}: {exc}")
    print("function end: " + ("OK" if not failures else f"{failures} FAILED"))
    sys.exit(1 if failures else 0)
