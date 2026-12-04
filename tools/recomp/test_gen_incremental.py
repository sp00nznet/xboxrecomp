"""A regeneration rewrites only the generated files whose bytes changed.

Every chunk includes recomp_funcs.h, so a header that moves with a hook slot
recompiles the whole program for one function. The translator's own path
(no symbols map, as BLiNX 1) must therefore:

- leave every file, and its mtime, alone on a second identical run;
- on a wrap added (the CLI's [mods] hook slot, or a recomp_manual.c wrap),
  rewrite only the wrapped function's chunk: the header, the dispatch table
  and the stubs keep their bytes and mtimes;
- give the first run's bytes back when the wrap is removed;
- say "Wrote" or "unchanged" per chunk and stub file, so the log tells which
  ones recompile.

The wrapped output is then compiled and linked with a slot file in the form
the CLI writes (xboxrecomp-cli hooks.slots_c) and a stub recomp_hook.h, and
run: a call to the wrapped function goes through the slot to its sub_X_gen
body. That proves the header no longer has to name sub_X_gen.

Run: python3 tools/recomp/test_gen_incremental.py (exit 77, a ctest skip,
when no C compiler is found: the translator half still runs first), or
through pytest. tests/gen_incremental runs it under ctest.
"""
import contextlib
import io
import os
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", ".."))

try:
    import capstone  # noqa: E402,F401  (the translator's disassembler)
except ImportError:
    if __name__ != "__main__":
        raise
    # ctest's interpreter is whatever CMake found; without the toolkit's
    # Python packages this is a skip, not a failure (tests/gen_incremental).
    print("skip: no capstone in %s (set XBOXRECOMP_PYTHON to the toolkit's "
          "Python)" % sys.executable)
    sys.exit(77)

from tools.recomp import config  # noqa: E402
from tools.recomp.__main__ import _wrap_generated_bodies  # noqa: E402
from tools.recomp.translator import BatchTranslator, FunctionTranslator  # noqa: E402

BASE = 0x00010000
F0, F1, F2, F3 = BASE, BASE + 0x20, BASE + 0x30, BASE + 0x40
UNRESOLVED = BASE + 0x50      # called, but no function start: a stub
WRAPPED = F1
OLD = 1_000_000_000           # an mtime no run in this test can produce


def _image():
    def call(at, target):
        return b"\xe8" + struct.pack("<i", target - (at + 5))

    img = call(F0, F1) + call(F0 + 5, UNRESOLVED) + b"\xc3"
    img += b"\xcc" * (F1 - BASE - len(img))
    img += b"\xb8\x07\x00\x00\x00\xc3"                   # mov eax, 7 ; ret
    img += b"\xcc" * (F2 - BASE - len(img)) + b"\xc3"
    img += b"\xcc" * (F3 - BASE - len(img)) + b"\xc3"
    img += b"\xcc" * (UNRESOLVED - BASE - len(img)) + b"\xc3"
    img += b"\xcc" * 16
    config._install(
        [config.Section(".text", BASE, len(img), 0x0000, len(img), True)],
        entry_point=BASE, kernel_thunk_addr=BASE, origin="gen-incremental-test")
    return img


def _db():
    def fn(va, size):
        return {"start": f"0x{va:08X}", "end": va + size, "_addr": va,
                "size": size, "name": f"sub_{va:08X}"}
    return {F0: fn(F0, 11), F1: fn(F1, 6), F2: fn(F2, 1), F3: fn(F3, 1)}


def _generate(out, wrapped=()):
    """One recomp run, as tools/recomp's main drives it: a fresh translator,
    wraps renamed to sub_X_gen, one function per chunk. Returns stderr."""
    img, db = _image(), _db()
    batch = BatchTranslator.__new__(BatchTranslator)
    batch.translator = FunctionTranslator(img, db)
    batch.func_db = db
    funcs = sorted(db.items())
    funcs, manual = _wrap_generated_bodies(batch, funcs, set(wrapped),
                                           set(wrapped))
    log = io.StringIO()
    with contextlib.redirect_stderr(log), contextlib.redirect_stdout(io.StringIO()):
        batch.translate_batch_split(funcs, out, chunk_size=1, verbose=True,
                                    manual=manual)
    return log.getvalue()


def _snapshot(out):
    snap = {}
    for name in sorted(os.listdir(out)):
        path = os.path.join(out, name)
        with open(path, "rb") as f:
            snap[name] = (f.read(), os.stat(path).st_mtime_ns)
    return snap


def _age(out):
    for name in os.listdir(out):
        os.utime(os.path.join(out, name), (OLD, OLD))


def _chunk_of(out, va):
    hits = [n for n in os.listdir(out) if n.startswith("recomp_0")
            and f"void sub_{va:08X}" in open(os.path.join(out, n)).read()]
    assert len(hits) == 1, hits
    return hits[0]


def _log_line(log, name):
    lines = [ln.strip() for ln in log.splitlines() if name in ln]
    assert len(lines) == 1, (name, log)
    return lines[0]


def test_an_identical_run_changes_no_file_and_no_mtime(tmp_path):
    out = str(tmp_path)
    _generate(out)
    _age(out)
    before = _snapshot(out)
    log = _generate(out)
    assert _snapshot(out) == before
    for name in before:
        if name.startswith("recomp_0") or name == "recomp_stubs_unresolved.c":
            assert _log_line(log, name).startswith("unchanged "), log
    assert "recomp_stubs_unresolved.c" in before


def test_a_wrap_rewrites_only_its_chunk_and_removing_it_restores(tmp_path):
    out = str(tmp_path)
    _generate(out)
    _age(out)
    plain = _snapshot(out)

    log = _generate(out, wrapped=[WRAPPED])
    wrapped = _snapshot(out)
    chunk = _chunk_of(out, WRAPPED)
    changed = {n for n in plain if wrapped[n] != plain[n]}
    assert changed == {chunk}, changed
    assert set(wrapped) == set(plain)
    text = wrapped[chunk][0].decode()
    assert f"void sub_{WRAPPED:08X}_gen(void)" in text
    header = wrapped["recomp_funcs.h"][0].decode()
    assert f"sub_{WRAPPED:08X}_gen" not in header
    assert header.count(f"void sub_{WRAPPED:08X}(void);") == 1, header
    assert "Hand-written overrides" not in header
    dispatch = wrapped["recomp_dispatch.c"][0].decode()
    assert f"(recomp_func_t)sub_{WRAPPED:08X} }}" in dispatch
    assert "_gen" not in dispatch
    assert _log_line(log, chunk).startswith("Wrote "), log
    others = [n for n in plain if n.startswith("recomp_0") and n != chunk]
    assert others
    for name in others:
        assert _log_line(log, name).startswith("unchanged "), log

    _generate(out)
    restored = _snapshot(out)
    assert {n: b for n, (b, _) in restored.items()} == \
        {n: b for n, (b, _) in plain.items()}
    assert {n for n in plain if restored[n][1] != plain[n][1]} == {chunk}


def test_a_hand_written_override_is_still_declared_once(tmp_path):
    # --manual-functions (no wrap): declared among the hand-written ones,
    # emitted nowhere, dispatched by its own name.
    out = str(tmp_path)
    img, db = _image(), _db()
    batch = BatchTranslator.__new__(BatchTranslator)
    batch.translator = FunctionTranslator(img, db)
    with contextlib.redirect_stderr(io.StringIO()), \
            contextlib.redirect_stdout(io.StringIO()):
        batch.translate_batch_split(sorted(db.items()), out, chunk_size=1,
                                    manual={F2})
    header = open(os.path.join(out, "recomp_funcs.h")).read()
    assert header.count(f"void sub_{F2:08X}(void)") == 1, header
    assert f"void sub_{F2:08X}(void);  /* 0x{F2:08X} */" in header
    assert f"(recomp_func_t)sub_{F2:08X} }}" in \
        open(os.path.join(out, "recomp_dispatch.c")).read()


# ── compile and link ─────────────────────────────────────────────────────

# The runtime's recomp_hook.h, cut to what the slot file uses: the call
# counts slot passes so the harness can see the body ran through the slot.
HOOK_H = r"""
#ifndef RECOMP_HOOK_H
#define RECOMP_HOOK_H
#include <stddef.h>
#include <stdint.h>
struct recomp_hook_chain;
struct recomp_hook_slot {
    uint32_t va; uint16_t ret_pop; uint8_t flags; uint8_t reserved;
    const struct recomp_hook_chain *volatile chain;
};
#define RECOMP_HOOK_SLOT_ST0 1u
extern int g_slot_calls;
#define RECOMP_HOOK_CALL(slot, body) do { (void)(slot); g_slot_calls++; (body)(); } while (0)
#define RECOMP_HOOK_SLOTS(table, n) \
    const struct recomp_hook_slot *recomp_hook_table_##table = (table);
#endif
"""

# xboxrecomp-cli hooks.slots_c, for the one wrapped function.
SLOTS_C = """/* Generated by xbr recomp from config/hook_functions.json: the mod hook
 * slots ([mods] hook_functions; mod-connectivity-layer D3). Do not edit. */

#include "recomp_hook.h"

static struct recomp_hook_slot s_hook_slots_gen[] = {{
    {{ 0x{va:08X}u, 0u, 0, 0, NULL }}, /* sub_{va:08X} */
}};
RECOMP_HOOK_SLOTS(s_hook_slots_gen, 1)

extern void sub_{va:08X}_gen(void);
void sub_{va:08X}(void)
{{
    RECOMP_HOOK_CALL(&s_hook_slots_gen[0], sub_{va:08X}_gen);
}}
"""

# Whatever the runtime defines that the fixture's code reaches, and a guest
# stack. main calls F0 as a guest call would: return address pushed, and
# F0's own ret pops it.
HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include "recomp_funcs.h"
ptrdiff_t g_xbox_mem_offset;
uint32_t g_xbox_code_lo = 0x00010000u, g_xbox_code_hi = 0x00020000u;
int g_force_return;
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
RECOMP_TLS uint32_t g_seh_ebp, g_fs_base, g_eflags, g_mxcsr;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top, g_df, g_fp_cmp;
RECOMP_TLS uint16_t g_fp_control_word, g_fp_cc;
volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE], g_icall_trace_idx;
volatile uint64_t g_icall_count, g_icall_guard_hits, g_icall_guard_misses;
int g_slot_calls;
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return 0; }
recomp_func_t recomp_lookup_kernel(uint32_t va) { (void)va; return 0; }
void recomp_icall_fail_log(uint32_t va) { (void)va; }
void recomp_icall_not_code_log(uint32_t va) { (void)va; }
static uint32_t guest[0x1000];
int main(void) {
    recomp_func_t f1 = recomp_lookup(0x%(f1)08Xu);
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)guest;
    g_esp = sizeof guest - 64;
    g_esp -= 4; MEM32(g_esp) = 0xDEADBEEFu;
    sub_%(f0)08X();
    if (g_eax != 7 || g_slot_calls != 1 || g_esp != sizeof guest - 64
            || f1 != (recomp_func_t)sub_%(f1)08X) {
        printf("FAIL eax=%%u slot=%%d esp=%%X\n", g_eax, g_slot_calls, g_esp);
        return 1;
    }
    printf("OK\n");
    return 0;
}
"""


class NoCompiler(Exception):
    pass


def compile_and_run(out):
    """Build the wrapped fixture with the slot file and run it. Returns the
    harness's stdout; raises NoCompiler when there is none."""
    from tools.recomp.c_fixture import command, compiler, is_msvc
    cc = compiler()
    if not cc:
        raise NoCompiler()
    with open(os.path.join(out, "recomp_hook.h"), "w") as f:
        f.write(HOOK_H)
    with open(os.path.join(out, "recomp_hook_slots.c"), "w") as f:
        f.write(SLOTS_C.format(va=WRAPPED))
    with open(os.path.join(out, "harness.c"), "w") as f:
        f.write(HARNESS % {"f0": F0, "f1": WRAPPED})
    srcs = sorted(os.path.join(out, n) for n in os.listdir(out)
                  if n.endswith(".c"))
    exe = os.path.join(out, "t.exe")
    # A call to an undeclared sub_X_gen must fail the build, not compile as
    # an implicit declaration: that is what shows the header need not name it.
    r = subprocess.run(command(cc, srcs, exe, include_dirs=[out],
                               gnu_flags=["-Werror=implicit-function-declaration"]),
                       cwd=out,
                       capture_output=True, text=True)
    assert r.returncode == 0, (r.stdout + r.stderr)[-3000:]
    # And the check bites: through the header alone sub_X_gen is undeclared.
    # GNU dialect only: MSVC takes an implicit declaration with a warning.
    if not is_msvc(cc):
        probe = os.path.join(out, "probe.c")
        with open(probe, "w") as f:
            f.write('#include "recomp_funcs.h"\n'
                    'void probe(void) { sub_%08X_gen(); }\n' % WRAPPED)
        r = subprocess.run(
            command(cc, [probe], os.path.join(out, "probe.o"),
                    include_dirs=[out], compile_only=True,
                    gnu_flags=["-Werror=implicit-function-declaration"]),
            cwd=out, capture_output=True, text=True)
        assert r.returncode != 0, "sub_X_gen compiled with only the header"
    r = subprocess.run([exe], capture_output=True, text=True, cwd=out,
                       timeout=30)
    assert r.returncode == 0 and r.stdout.startswith("OK"), r.stdout + r.stderr
    return r.stdout


def test_wrapped_chunks_compile_and_link_with_the_slot_file(tmp_path):
    out = str(tmp_path)
    _generate(out, wrapped=[WRAPPED])
    try:
        compile_and_run(out)
    except NoCompiler:
        import pytest
        pytest.skip("no C compiler on PATH")


def main():
    import pathlib
    for name, test in sorted(globals().items()):
        if not name.startswith("test_") or name.endswith("_slot_file"):
            continue
        with tempfile.TemporaryDirectory() as tmp:
            test(pathlib.Path(tmp))
        print(f"ok   {name}")
    with tempfile.TemporaryDirectory() as tmp:
        _generate(tmp, wrapped=[WRAPPED])
        try:
            compile_and_run(tmp)
        except NoCompiler:
            print("translator half passed; skip "
                  "test_wrapped_chunks_compile_and_link_with_the_slot_file:"
                  " no C compiler")
            return 77
    print("ok   test_wrapped_chunks_compile_and_link_with_the_slot_file")
    return 0


if __name__ == "__main__":
    sys.exit(main())
