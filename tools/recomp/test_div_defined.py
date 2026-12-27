"""div and idiv give one answer on every host where x86 raises #DE.

A zero divisor gives quotient 0 and remainder the dividend, and a signed
divide of the most negative dividend by -1 wraps (remainder 0): what arm64's
udiv/sdiv compute. x86-64 hosts died on SIGFPE there, so a Mac and a PC in
one netplay session could not agree (coop-p1-lockstep D12). Each width and
signedness is lifted, compiled and run on this host; the run must not trap
and must give the arm64 answer.
"""

from .test_lifter_rmw_read_once import PRELUDE, _build_and_run, _lift, _reg

_FUNCS = "".join(
    f"static void {m}{w}(void) {{\n    {_lift(m, [_reg(r)])}\n}}\n"
    for m in ("div", "idiv")
    for w, r in ((8, "bl"), (16, "bx"), (32, "ebx"))
)

_MAIN = r"""
static int fails;
static void want(const char *what, uint32_t got_a, uint32_t got_d,
                 uint32_t a, uint32_t d) {
    if (got_a != a || got_d != d) {
        printf("%s: eax 0x%X edx 0x%X, want 0x%X 0x%X\n", what, got_a, got_d, a, d);
        fails++;
    }
}
int main(void) {
    /* zero divisors: quotient 0, remainder the dividend's low part */
    eax = 0xAAAA1234u; edx = 0xBBBB0000u; ebx = 0; div8();
    want("div8/0", eax, edx, 0xAAAA3400u, 0xBBBB0000u);   /* al 0, ah = ax low */
    eax = 0xAAAA1234u; edx = 0xBBBB5678u; ebx = 0; div16();
    want("div16/0", eax, edx, 0xAAAA0000u, 0xBBBB1234u);  /* ax 0, dx = the low half of dx:ax */
    eax = 0x12345678u; edx = 0x9u; ebx = 0; div32();
    want("div32/0", eax, edx, 0u, 0x12345678u);
    eax = 0xAAAAFF85u; edx = 0; ebx = 0; idiv8();          /* ax = -123 */
    want("idiv8/0", eax, edx, 0xAAAA8500u, 0u);
    eax = 0x0000FFFFu; edx = 0x0000FFFFu; ebx = 0; idiv16(); /* dx:ax = -1 */
    want("idiv16/0", eax, edx, 0u, 0xFFFFu);
    eax = 0xFFFFFFF9u; edx = 0xFFFFFFFFu; ebx = 0; idiv32(); /* -7 */
    want("idiv32/0", eax, edx, 0u, 0xFFFFFFF9u);
    /* the most negative dividend by -1: the quotient wraps, remainder 0 */
    eax = 0x00000000u; edx = 0x00008000u; ebx = 0xFFFFu; idiv16();
    want("idiv16 min/-1", eax, edx, 0u, 0u);
    eax = 0u; edx = 0x80000000u; ebx = 0xFFFFFFFFu; idiv32();
    want("idiv32 min/-1", eax, edx, 0u, 0u);
    /* ordinary divides are unchanged */
    eax = 100u; edx = 0; ebx = 7u; div32();
    want("div32 100/7", eax, edx, 14u, 2u);
    eax = (uint32_t)-100; edx = 0xFFFFFFFFu; ebx = 7u; idiv32();
    want("idiv32 -100/7", eax, edx, (uint32_t)-14, (uint32_t)-2);
    eax = (uint32_t)-100; edx = 0xFFFFFFFFu; ebx = 0xFFFFFFFFu; idiv32();
    want("idiv32 -100/-1", eax, edx, 100u, 0u);
    if (!fails) printf("OK\n");
    return fails != 0;
}
"""


def test_division_never_traps_and_matches_arm64():
    ran = _build_and_run(PRELUDE + _FUNCS + _MAIN)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert "OK" in ran.stdout
