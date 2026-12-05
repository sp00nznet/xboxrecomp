"""disassemble_function(cache=True) keeps a function's listing for the next
identical call: same start, same bytes, same resync points.

Discovery and translation decode each whole function three or four times.
The per-instruction cache already shares the Instruction objects; this keeps
the listing too, so the linear sweep and its resync passes run once.
"""
from .disasm import Disassembler

BASE = 0x10000
# 0: push ebp | 1: mov ebp, esp | 3: je 11 | 5: mov eax, 1 | 10: ret
# 11: xor eax, eax | 13: ret
CODE = bytes.fromhex("55" "8bec" "7406" "b801000000" "c3" "31c0" "c3")
END = BASE + len(CODE)


def _counting():
    d = Disassembler()
    calls = []
    inner = d._disassemble_function
    d._disassemble_function = lambda *a: calls.append(a) or inner(*a)
    return d, calls


def test_a_repeated_call_decodes_once():
    d, calls = _counting()
    first = d.disassemble_function(CODE, BASE, END, cache=True)
    again = d.disassemble_function(CODE, BASE, END, cache=True)
    assert len(calls) == 1
    assert again == first and again is not first


def test_the_caller_owns_the_list_it_gets():
    d = Disassembler()
    first = d.disassemble_function(CODE, BASE, END, cache=True)
    n = len(first)
    first.clear()
    assert len(d.disassemble_function(CODE, BASE, END, cache=True)) == n


def test_other_bytes_or_resync_points_decode_again():
    d, calls = _counting()
    d.disassemble_function(CODE, BASE, END, cache=True)
    other = CODE[:11] + bytes.fromhex("33c0") + CODE[13:]   # xor -> xor r, r/m
    changed = d.disassemble_function(other, BASE, END, cache=True)
    assert changed[-2].bytes_hex == "33c0"
    d.disassemble_function(CODE, BASE, END, resync={BASE + 11}, cache=True)
    assert len(calls) == 3
    # Resync points are a set: their order is not part of the key.
    d.disassemble_function(CODE, BASE, END, resync=[BASE + 11, BASE + 5],
                           cache=True)
    d.disassemble_function(CODE, BASE, END, resync=[BASE + 5, BASE + 11],
                           cache=True)
    assert len(calls) == 4


def test_bytes_past_the_end_are_not_part_of_the_key():
    d, calls = _counting()
    d.disassemble_function(CODE + b"\xcc" * 4, BASE, END, cache=True)
    d.disassemble_function(CODE + b"\x90" * 4, BASE, END, cache=True)
    assert len(calls) == 1


def test_without_cache_nothing_is_kept():
    d, calls = _counting()
    d.disassemble_function(CODE, BASE, END)
    d.disassemble_function(CODE, BASE, END)
    assert len(calls) == 2
    d.disassemble_function(CODE, BASE, END, cache=True)
    assert len(calls) == 3


def test_a_cached_listing_matches_an_uncached_one():
    for resync in (None, {BASE + 11}):
        cached = Disassembler().disassemble_function(
            CODE, BASE, END, resync=resync, cache=True)
        plain = Disassembler().disassemble_function(
            CODE, BASE, END, resync=resync)
        assert ([(i.address, i.bytes_hex) for i in cached]
                == [(i.address, i.bytes_hex) for i in plain])
