"""A loop back to the function entry: the entry block is a flag join.

The caller's flags and the back edge's meet at the entry, so the entry reads
them from g_eflags (JOIN_EFLAGS) and the back edge writes them there. This is
the string-level form of upstream's test_call_flags entry_loop case, which
compiles and runs the C and so needs MSVC.
"""
from tools.recomp.test_flag_fallbacks import BASE, translator_for


def lift(hexcode):
    ft, db = translator_for(bytes.fromhex(hexcode), [BASE])
    return ft.translate_function(BASE, db[BASE]), ft.flag_fallbacks


def back_edge(code):
    # The back edge's block: from the first instruction after the entry jcc
    # to its jmp back.
    return code.split('loc_00010002: ;', 1)[1].split('goto loc_00010000;', 1)[0]


def test_an_entry_jb_reads_the_callers_carry_and_the_back_edge_publishes_cf():
    # entry: jb out; add ecx,-1; adc edx,edx; jmp entry; out: mov eax,ecx; ret
    code, ff = lift('7207' '83c1ff' '11d2' 'ebf7' '89c8' 'c3')
    assert 'if ((g_eflags & 1u) /* join eflags */) goto loc_00010009;' in code
    assert 'g_eflags = (g_eflags & ~0x1u) | ((_cf) ? 0x1u : 0u);' in back_edge(code)
    # adc on the first pass reads the caller's carry, not 0.
    assert 'int _cf = g_eflags & 1u; /* carry flag */' in code
    assert ff.summary()['live_unassigned'] == 0


def test_an_entry_je_reads_the_callers_zero_and_the_back_edge_publishes_zf():
    # entry: je out; add ecx,-1; adc edx,edx; jmp entry; out: mov eax,ecx; ret
    code, ff = lift('7407' '83c1ff' '11d2' 'ebf7' '89c8' 'c3')
    assert 'if ((g_eflags & 0x40u) /* join eflags */) goto loc_00010009;' in code
    assert 'g_eflags = (g_eflags & ~0x40u) | (((_fa == 0)) ? 0x40u : 0u);' in back_edge(code)
    assert 'int _cf = g_eflags & 1u; /* carry flag */' in code
    assert ff.summary()['live_unassigned'] == 0
