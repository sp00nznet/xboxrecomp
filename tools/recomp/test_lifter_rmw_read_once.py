"""A memory read-modify-write reads its operand once, as x86 does.

Guest memory operands lift to volatile MEMn accesses, so every textual read
is its own load. `add [mem], eax` used to load the destination for the carry,
again for the sum and a third time, after the store, for the flag snapshot;
`sub eax, [mem]` loaded its source for _fb, the carry and the difference,
and `sbb eax, [mem]` for the result and the overflow; a 32-bit `div [mem]`
loaded the divisor for the quotient and again for the remainder. Another
guest thread, or a trapped hardware register, could hand each load a different
value, and the flags then described a result that was never stored. The lifts now load once into a local and take the carry, the
stored value and the snapshot from it (Lifter._rmw_block).

The fixture counts every MEMn access: a memory destination must cost exactly
one load and one store, a memory source or divisor one load. Each memory form
is also run against the register form of the same instruction, which this
change leaves byte-identical, so the value, _fa/_fas/_fb and _cf have to agree
too. The old lifter fails the counts.

`div eax` reads its divisor after eax already holds the quotient when the
divisor is read per use; it is checked against 64-bit arithmetic here.

Last, the shl/shr count: x86 masks it to five bits at every operand width,
and the sweep checks the lifted shift against that across counts 0..63,
including CF and the masked-zero count that must leave CF alone.
"""

import os
import subprocess
import tempfile

import pytest

from .c_fixture import command, compiler
from .disasm import Instruction, Operand
from .lifter import Lifter

PRELUDE = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint32_t eax, ebx, ecx, edx;
static uint32_t _fa, _fb;
static int32_t _fas, _fbs;
static int _cf;
static uint8_t ram[16];
static unsigned touches;
static void *touch(uint32_t a) { touches++; return ram + a; }
#define MEM8(a)  (*(volatile uint8_t *)touch(a))
#define MEM16(a) (*(volatile uint16_t *)touch(a))
#define MEM32(a) (*(volatile uint32_t *)touch(a))
#define LO8(r)  ((uint8_t)((r) & 0xFF))
#define HI8(r)  ((uint8_t)(((r) >> 8) & 0xFF))
#define LO16(r) ((uint16_t)((r) & 0xFFFF))
#define SET_LO8(r, v)  ((r) = ((r) & 0xFFFFFF00u) | ((uint32_t)(uint8_t)(v)))
#define SET_HI8(r, v)  ((r) = ((r) & 0xFFFF00FFu) | (((uint32_t)(uint8_t)(v)) << 8))
#define SET_LO16(r, v) ((r) = ((r) & 0xFFFF0000u) | ((uint32_t)(uint16_t)(v)))
static const uint32_t vals[] = {
    0u, 1u, 2u, 0x7Fu, 0x80u, 0xFFu, 0x100u, 0x7FFFu, 0x8000u, 0xFFFFu,
    0x10000u, 0x7FFFFFFFu, 0x80000000u, 0x80000001u, 0xFFFFFFFFu,
    0xDEADBEEFu, 0x12345678u, 0x0000FF80u };
#define NV (sizeof vals / sizeof vals[0])
"""

_DREG = {1: "dl", 2: "dx", 4: "edx"}
_AREG = {1: "al", 2: "ax", 4: "eax"}
_MASK = {1: 0xFF, 2: 0xFFFF, 4: 0xFFFFFFFF}


def _reg(name):
    return Operand(type="reg", reg=name)


def _imm(value):
    return Operand(type="imm", imm=value)


def _mem(width):
    return Operand(type="mem", mem_disp=0, mem_size=width)


def _lift(mnemonic, operands, needs_cf=True):
    lifter = Lifter()
    lifter.needs_cf = needs_cf
    insn = Instruction(0, 3, mnemonic, "", "", operands=operands)
    return "\n    ".join(lifter.lift_instruction(insn))


def _build_and_run(source):
    cc = compiler()
    if not cc:
        pytest.skip("C compiler unavailable")
    with tempfile.TemporaryDirectory(prefix="rmw-once-") as tmp:
        c, exe = os.path.join(tmp, "t.c"), os.path.join(tmp, "t.exe")
        with open(c, "w") as f:
            f.write(source)
        built = subprocess.run(command(cc, [c], exe), check=False,
                               capture_output=True, text=True)
        assert built.returncode == 0, built.stdout + built.stderr + source
        return subprocess.run([exe], check=False, capture_output=True,
                              text=True)


# (mnemonic, width, second operand or None, "dst" for a memory destination
# or "src" for a memory source)
_DST_CASES = [(m, w, src)
              for w in (1, 2, 4)
              for m, src in (("add", "eax"), ("sub", "eax"), ("and", "eax"),
                             ("or", 0x5A), ("xor", "eax"), ("adc", "eax"),
                             ("sbb", 0x3C), ("inc", None), ("dec", None),
                             ("neg", None), ("shl", "cl"), ("shr", "cl"),
                             ("sar", "cl"), ("shl", 1), ("sar", 7))]
_SRC_CASES = [(m, w) for w in (1, 2, 4)
              for m in ("add", "sub", "and", "or", "xor", "adc", "sbb")]


def _second(src, width):
    if src is None:
        return []
    if isinstance(src, int):
        return [_imm(src)]
    return [_reg(_AREG[width] if src == "eax" else src)]


def _rmw_source():
    """Each memory form beside its register form, run over the same inputs."""
    funcs, checks = [], []
    for i, (m, w, src) in enumerate(_DST_CASES):
        second = _second(src, w)
        funcs.append(f"static void mem_{i}(void) {{\n    "
                     f"{_lift(m, [_mem(w)] + second)}\n}}\n"
                     f"static void reg_{i}(void) {{\n    "
                     f"{_lift(m, [_reg(_DREG[w])] + second)}\n}}")
        checks.append((f"mem_{i}", f"reg_{i}", f"{m} [m{w * 8}]", w, 2))
    base = len(_DST_CASES)
    for j, (m, w) in enumerate(_SRC_CASES):
        i = base + j
        a = _reg(_AREG[w])
        funcs.append(f"static void mem_{i}(void) {{\n    "
                     f"{_lift(m, [a, _mem(w)])}\n}}\n"
                     f"static void reg_{i}(void) {{\n    "
                     f"{_lift(m, [a, _reg(_DREG[w])])}\n}}")
        checks.append((f"mem_{i}", f"reg_{i}", f"{m} {a.reg}, [m{w * 8}]",
                       w, 1))

    body = []
    for mem_fn, reg_fn, name, w, want in checks:
        mask = f"0x{_MASK[w]:X}u"
        body.append(f"""
    for (unsigned i = 0; i < NV; i++) for (unsigned j = 0; j < NV; j++)
    for (int cf = 0; cf < 2; cf++) {{
        uint32_t a = vals[i], b = vals[j];
        uint32_t m = a & {mask};
        /* memory form */
        memset(ram, 0, sizeof ram); memcpy(ram, &m, {w});
        eax = b; ecx = b; edx = 0xCAFEF00Du; _cf = cf;
        _fa = _fb = 0xA5A5A5A5u; _fas = _fbs = 0;
        touches = 0; {mem_fn}();
        unsigned t = touches;
        uint32_t m_out = 0; memcpy(&m_out, ram, {w});
        uint32_t m_eax = eax, m_fa = _fa, m_fb = _fb;
        int32_t m_fas = _fas; int m_cf = _cf;
        /* register form: edx (or dl/dx) holds the operand */
        eax = b; ecx = b; _cf = cf; edx = (0xCAFEF00Du & ~{mask}) | m;
        _fa = _fb = 0xA5A5A5A5u; _fas = _fbs = 0;
        {reg_fn}();
        uint32_t r_out = edx & {mask};
        if (t != {want}) {{
            printf("%s: %u guest accesses, want {want}\\n", "{name}", t);
            return 1;
        }}
        if (m_out != r_out || m_eax != eax
            || m_fa != _fa || m_fas != _fas || m_fb != _fb || m_cf != _cf) {{
            printf("%s a=0x%X b=0x%X cf=%d: mem 0x%X fa 0x%X fb 0x%X cf %d"
                   " / reg 0x%X fa 0x%X fb 0x%X cf %d\\n", "{name}", a, b, cf,
                   m_out, m_fa, m_fb, m_cf, r_out, _fa, _fb, _cf);
            return 1;
        }}
    }}""")
    return (PRELUDE + "\n".join(funcs)
            + "\nint main(void) {" + "".join(body)
            + '\n    printf("OK\\n");\n    return 0;\n}\n')


def test_memory_rmw_reads_once_and_matches_the_register_form():
    ran = _build_and_run(_rmw_source())
    assert ran.returncode == 0, ran.stdout + ran.stderr


def test_memory_divisor_is_read_once_and_divides_like_the_register():
    """div/idiv [m32] against x86's 64-by-32 divide, one load each."""
    funcs = (f"static void d_mem(void) {{\n    {_lift('div', [_mem(4)])}\n}}\n"
             f"static void i_mem(void) {{\n    {_lift('idiv', [_mem(4)])}\n}}\n")
    main = r"""
int main(void) {
    static const uint32_t ds[] = {1u, 3u, 7u, 0x10u, 0x80000001u, 0xFFFFFFFFu,
                                  0x12345u};
    for (unsigned i = 0; i < NV; i++) for (unsigned k = 0; k < 7; k++) {
        uint32_t d = ds[k], lo = vals[i];
        memcpy(ram, &d, 4); eax = lo; edx = 0; touches = 0; d_mem();
        if (touches != 1 || eax != lo / d || edx != lo % d) {
            printf("div lo=0x%X d=0x%X: q 0x%X r 0x%X, %u accesses\n",
                   lo, d, eax, edx, touches);
            return 1;
        }
        int32_t sd = (int32_t)d, sl = (int32_t)lo;
        if (sd == -1) continue;            /* INT_MIN / -1 faults on x86 */
        memcpy(ram, &d, 4); eax = lo; edx = sl < 0 ? 0xFFFFFFFFu : 0;
        touches = 0; i_mem();
        if (touches != 1 || (int32_t)eax != sl / sd || (int32_t)edx != sl % sd) {
            printf("idiv lo=0x%X d=0x%X: q 0x%X r 0x%X, %u accesses\n",
                   lo, d, eax, edx, touches);
            return 1;
        }
    }
    printf("OK\n");
    return 0;
}
"""
    ran = _build_and_run(PRELUDE + funcs + main)
    assert ran.returncode == 0, ran.stdout + ran.stderr


def test_div_eax_takes_the_remainder_against_the_divisor():
    """`div eax` / `idiv eax`: the divisor is eax as it was before the
    quotient replaced it. Read per use, the remainder came out as
    dividend % quotient, which differs once the true remainder is at least
    the quotient: edx:eax = 1:0x80000001 gives q = 2, r = 0x7FFFFFFF."""
    funcs = (f"static void d_eax(void) {{\n    {_lift('div', [_reg('eax')])}\n}}\n"
             f"static void i_eax(void) {{\n    {_lift('idiv', [_reg('eax')])}\n}}\n")
    main = r"""
int main(void) {
    static const uint32_t his[] = {0u, 1u, 2u, 0x7FFFu};
    static const uint32_t los[] = {0x80000001u, 0xC0000000u, 0xFFFFFFFFu,
                                   0x80000000u, 7u, 0x12345678u};
    for (unsigned h = 0; h < 4; h++) for (unsigned l = 0; l < 6; l++) {
        uint32_t hi = his[h], lo = los[l];
        uint64_t n = ((uint64_t)hi << 32) | lo;
        if (hi >= lo) continue;            /* quotient overflow: #DE on x86 */
        edx = hi; eax = lo; d_eax();
        if (eax != (uint32_t)(n / lo) || edx != (uint32_t)(n % lo)) {
            printf("div eax %X:%X: q 0x%X r 0x%X, want 0x%X 0x%X\n", hi, lo,
                   eax, edx, (uint32_t)(n / lo), (uint32_t)(n % lo));
            return 1;
        }
    }
    /* idiv: the divisor is the low word itself. 1:0x40000001 over
       0x40000001 is 4 rem 0x3FFFFFFD, the case the per-use read got wrong
       (it gave n % 4 = 1); the rest are plain and negative. */
    struct { uint32_t hi, lo; } ic[] = {{1u, 0x40000001u}, {0, 7u},
                                        {0xFFFFFFFFu, 0xFFFFFFFDu},
                                        {1u, 0x7FFFFFFFu},
                                        {0xFFFFFFFFu, 0x80000001u}};
    for (unsigned k = 0; k < sizeof ic / sizeof ic[0]; k++) {
        int64_t n = (int64_t)(((uint64_t)ic[k].hi << 32) | ic[k].lo);
        int32_t d = (int32_t)ic[k].lo;
        edx = ic[k].hi; eax = ic[k].lo; i_eax();
        if ((int32_t)eax != (int32_t)(n / d) || (int32_t)edx != (int32_t)(n % d)) {
            printf("idiv eax %X:%X: q 0x%X r 0x%X, want 0x%X 0x%X\n",
                   ic[k].hi, ic[k].lo, eax, edx,
                   (uint32_t)(n / d), (uint32_t)(n % d));
            return 1;
        }
    }
    printf("OK\n");
    return 0;
}
"""
    ran = _build_and_run(PRELUDE + funcs + main)
    assert ran.returncode == 0, ran.stdout + ran.stderr


def _double_shift_source(mutate=lambda text: text):
    """shld/shrd [m16/m32], bx/ebx, cl beside the dx/edx register form.

    mutate rewrites the memory form's lifted text, so the harness can be shown
    to reject a lift that wires _d and _r the wrong way round."""
    funcs, calls = [], []
    for width in (2, 4):
        bits = width * 8
        mask = f"0x{_MASK[width]:X}u"
        src = _reg("bx" if width == 2 else "ebx")
        for m in ("shld", "shrd"):
            name = f"{m}_{width}"
            mem_text = mutate(_lift(m, [_mem(width), src, _reg("cl")]))
            reg_text = _lift(m, [_reg(_DREG[width]), src, _reg("cl")])
            funcs.append(f"static void {name}_mem(void) {{\n    {mem_text}\n}}\n"
                         f"static void {name}_reg(void) {{\n    {reg_text}\n}}")
            calls.append(f"""
    for (unsigned i = 0; i < NV; i++) for (unsigned j = 0; j < NV; j += 3)
    for (uint32_t cnt = 0; cnt < 40; cnt++) {{
        uint32_t v = vals[i] & {mask}, b = vals[j], c = cnt & 31u;
        /* a masked count of 0, or one past the 16-bit width, does nothing:
           no load, no store, no flags */
        unsigned want = (c && c < {bits}) ? 2 : 0;
        memset(ram, 0, sizeof ram); memcpy(ram, &v, {width});
        ebx = b; ecx = 0xABCDEF00u | cnt; _fa = 0xA5A5A5A5u; _fas = 0;
        touches = 0; {name}_mem();
        unsigned t = touches;
        uint32_t m_out = 0; memcpy(&m_out, ram, {width});
        uint32_t m_fa = _fa; int32_t m_fas = _fas;
        ebx = b; ecx = 0xABCDEF00u | cnt; _fa = 0xA5A5A5A5u; _fas = 0;
        edx = (0xCAFEF00Du & ~{mask}) | v;
        {name}_reg();
        if (t != want || m_out != (edx & {mask}) || m_fa != _fa
            || m_fas != _fas || (!want && (m_out != v || m_fa != 0xA5A5A5A5u))) {{
            printf("{name} v=0x%X b=0x%X cnt=%u: %u accesses (want %u),"
                   " mem 0x%X fa 0x%X / reg 0x%X fa 0x%X\\n", v, b, cnt, t,
                   want, m_out, m_fa, edx & {mask}, _fa);
            return 1;
        }}
    }}""")
    return (PRELUDE + "\n".join(funcs) + "\nint main(void) {"
            + "".join(calls) + '\n    printf("OK\\n");\n    return 0;\n}\n')


def test_double_shift_on_memory_reads_once_and_matches_the_register():
    """shld/shrd [mem]: one load and one store inside the count guard, the
    register form's value and flags, and nothing at all for a masked count of
    zero or a count at or past the operand width."""
    ran = _build_and_run(_double_shift_source())
    assert ran.returncode == 0, ran.stdout + ran.stderr


@pytest.mark.parametrize("old, new", (
    ("_fa = (uint32_t)(_r)", "_fa = (uint32_t)(_d)"),   # flags from the input
    ("(0) = _r;", "(0) = _d;"),                          # stores the input
    ("_fa = (uint32_t)(_r)", "_fa = (uint32_t)(MEM32(0))"),  # reads again
))
def test_double_shift_harness_rejects_miswired_locals(old, new):
    def mutate(text):
        assert old in text, text
        return text.replace(old, new)
    ran = _build_and_run(_double_shift_source(mutate))
    assert ran.returncode != 0, ran.stdout


@pytest.mark.parametrize("mnemonic", ("shl", "sal", "shr"))
@pytest.mark.parametrize("count", (_reg("cl"), _imm(1), _imm(33)))
def test_every_shift_count_carries_the_five_bit_mask(mnemonic, count):
    for width in (1, 2, 4):
        for dst in (_reg(_AREG[width]), _mem(width)):
            text = _lift(mnemonic, [dst, count])
            assert "& 31u)" in text, text


def test_shift_by_cl_matches_x86_with_the_count_masked():
    """shl/shr at 8, 16 and 32 bits, register and memory, counts 0..63.

    x86 masks the count to five bits first, so a count of 32 is a shift by
    nothing and 33 a shift by one, and a byte shifted by 8..31 comes out zero.
    CF is the last bit shifted out for counts 1..width, and a masked count of
    zero leaves CF alone. Past the width CF is undefined on x86 and is not
    checked."""
    funcs, calls = [], []
    for width in (1, 2, 4):
        bits = width * 8
        mask = f"0x{_MASK[width]:X}u"
        for m, op in (("shl", "<<"), ("shr", ">>")):
            for kind, dst in (("reg", _reg(_AREG[width])), ("mem", _mem(width))):
                name = f"{m}_{kind}_{width}"
                funcs.append(f"static void {name}(void) {{\n    "
                             f"{_lift(m, [dst, _reg('cl')])}\n}}")
                read = "eax" if kind == "reg" else "m_out"
                carry_bit = (f"(v >> ({bits} - c)) & 1u" if op == "<<"
                             else "(v >> (c - 1)) & 1u")
                calls.append(f"""
    for (unsigned i = 0; i < NV; i++) for (uint32_t cnt = 0; cnt < 64; cnt++)
    for (int cf = 0; cf < 2; cf++) {{
        uint32_t v = vals[i] & {mask}, c = cnt & 31u, m_out = 0;
        memset(ram, 0, sizeof ram); memcpy(ram, &v, {width});
        eax = {"v" if kind == "reg" else "0"}; ecx = 0xABCDEF00u | cnt; _cf = cf;
        {name}();
        memcpy(&m_out, ram, {width});
        uint32_t got = ({read}) & {mask};
        uint32_t want = (uint32_t)((uint64_t)v {op} c) & {mask};
        int want_cf = c == 0 ? cf : (c <= {bits} ? (int)({carry_bit}) : _cf);
        if (got != want || _cf != want_cf) {{
            printf("{name} v=0x%X cnt=%u: 0x%X cf %d, want 0x%X cf %d\\n",
                   v, cnt, got, _cf, want, want_cf);
            return 1;
        }}
    }}""")
    source = (PRELUDE + "\n".join(funcs) + "\nint main(void) {"
              + "".join(calls) + '\n    printf("OK\\n");\n    return 0;\n}\n')
    ran = _build_and_run(source)
    assert ran.returncode == 0, ran.stdout + ran.stderr
