"""How much of a game's executable code the recompiler translated.

Reads what `analyze` and `recomp` already wrote (analysis/disasm,
analysis/recomp/summary.json, gen/), plus the XBE, and answers:

- code bytes and instructions inside translated functions, against every
  byte of the sections the disassembler treats as code;
- the gaps no function covers, each classified as padding, data (a string,
  a pointer table, a run of constants), code or unknown, with the method
  that classified it;
- the instructions that lift to RECOMP_UNIMPL, by mnemonic, and the
  unresolved stubs;
- the functions replaced or wrapped by hand (gen's dispatch table points
  at a function gen has no body for, or at a sub_X_gen wrapper);
- indirect-call and jump-table targets the disassembler found, against the
  dispatch misses a run logged ([ICALL] Failed to resolve VA ...) and the
  seeds marked "observed".

Classifying a gap as code (`code_regions`) is a proposal: each region is a
seed candidate (config/seed_functions.json, without "observed"). A gap has
no static caller, but it may still be reached through a table (the CRT's
math entries are), so a seed adds a body the game may run; the gen diff and
the goldens confirm the rest of gen is unchanged.

Functions whose lift holds an opcode only data decodes to (an XDK section
read as code from a stray call target) are counted as suspect, not as
translated, and their RECOMP_UNIMPL sites are listed per function.

XDK library blocks: given the imported XDK library names (the CLI's
`xdklib` and `xbsdb`, [pipeline] xdk_symbols and imported_symbols), each
code section with hits gets blocks known to be XDK library: a library
section (D3D, DSOUND, XPP, ...) whole, and in .text each run of library
functions, which goes on across at most 8 other function starts, since
.text mixes the game's code with XAPI, the C runtime and D3DX helpers.
Residue in a block is library code or data, not game code.

    python -m tools.translation_coverage GAME_ROOT [--gen DIR] [--logs DIR]...
        [--ghidra-functions JSON] [--library-symbols TOML]... [--json OUT] [--seeds-out OUT]
"""

import bisect
import glob
import json
import os
import re
import struct
from collections import Counter

PAD_BYTES = frozenset(b"\xcc\x90\x00")
# The multi-byte no-ops MSVC aligns with: mov edi, edi and the lea forms.
# A switch's jump table follows its function after one of them, so a gap
# that starts with one is padding, then the table.
FILLERS = (b"\x8d\xa4\x24\x00\x00\x00\x00", b"\x8d\x9b\x00\x00\x00\x00",
           b"\x8d\x64\x24\x00", b"\x8d\x49\x00", b"\x8b\xff")


def _crc32_table():
    out = set()
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ 0xEDB88320 if c & 1 else c >> 1
        out.add(c)
    return frozenset(out)


# Constant tables libraries link in whole: their dwords read as noise.
CRC32_TABLE = _crc32_table()
# Opcodes compilers do not emit in game code: a linear sweep that meets one
# is reading data (ASCII and float bytes decode to these). Not fwait (x87
# code), nor sti/cli (the XDK's kernel-facing code has both).
DATA_MNEMONICS = frozenset(
    "aaa aad aam aas daa das arpl bound into lds les hlt in insb insd insw out outsb "
    "outsd outsw salc int1 int3 icebp retf iretd sldt sgdt "
    "sidt lgdt lidt ljmp lcall".split()
)
# What starts a function in MSVC output: push ebp; mov ebp, esp / sub esp,
# imm / push of a callee-saved register then a mov or sub.
PROLOGUES = (b"\x55\x8b\xec", b"\x83\xec", b"\x81\xec", b"\x56\x8b", b"\x53\x8b", b"\x57\x8b",
             b"\x55\x8b", b"\x6a\xff\x68", b"\x64\xa1\x00\x00\x00\x00")
DISPATCH = re.compile(r"\{\s*0x([0-9A-Fa-f]{8})u?,\s*\(recomp_func_t\)\s*([A-Za-z_][A-Za-z0-9_]*)\s*\}")
DEF = re.compile(r"^void ([A-Za-z_][A-Za-z0-9_]*)\(void\)\s*\{?\s*$", re.M)
LABEL = re.compile(r"^loc_([0-9A-Fa-f]{8}):", re.M)
UNIMPL = re.compile(r'RECOMP_UNIMPL\("([^"]+)",\s*0x([0-9A-Fa-f]+)u?\)')
ICALL = re.compile(rb"\[ICALL\] Failed to resolve VA 0x([0-9A-Fa-f]{8})")
INDIRECT_METHODS = ("imm_ref_target", "indirect_call_slot", "jump_table_follower",
                    "seed_vtable_thunk", "seed", "observed_seed")


def read_xbe(path):
    """(base, [(name, va, vsize, bytes)]) of an XBE: each section's raw
    bytes, zero-filled to its virtual size."""
    with open(path, "rb") as f:
        data = f.read()
    base, = struct.unpack_from("<I", data, 0x104)
    n, hdrs = struct.unpack_from("<II", data, 0x11C)
    out = []
    for i in range(n):
        o = hdrs - base + i * 56
        _flags, va, vsize, raw, rsize, name_va = struct.unpack_from("<IIIIII", data, o)
        no = name_va - base
        name = data[no:data.index(b"\0", no)].decode("latin1")
        out.append((name, va, vsize, data[raw:raw + min(rsize, vsize)].ljust(vsize, b"\0")))
    return base, out


def merge(intervals):
    out = []
    for a, b in sorted(intervals):
        if out and a <= out[-1][1]:
            out[-1][1] = max(out[-1][1], b)
        else:
            out.append([a, b])
    return out


def gaps(lo, hi, covered):
    """[(a, b)] inside [lo, hi) that no covered interval touches."""
    out, at = [], lo
    for a, b in covered:
        if b <= lo or a >= hi:
            continue
        if a > at:
            out.append((at, a))
        at = max(at, b)
    if at < hi:
        out.append((at, hi))
    return out


def strip_padding(raw, a):
    """The gap without its padding at both ends: (a, b) or None. Leading
    MSVC alignment fillers are padding too, unless a frame prologue follows
    (mov edi, edi; push ebp; mov ebp, esp is a hot-patchable entry)."""
    i, j = 0, len(raw)
    while i < j:
        if raw[i] in PAD_BYTES:
            i += 1
            continue
        f = next((f for f in FILLERS if raw.startswith(f, i)), None)
        if f is None or raw.startswith(b"\x55\x8b\xec", i + len(f)):
            break
        i += len(f)
    while j > i and raw[j - 1] in PAD_BYTES:
        j -= 1
    return None if i == j else (a + i, a + j)


def is_text(raw):
    if len(raw) < 4:
        return False
    printable = sum(1 for c in raw if 32 <= c < 127 or c in (9, 10, 13, 0))
    return printable / len(raw) >= 0.95 and any(65 <= c < 123 for c in raw)


def pointer_run(raw, in_image):
    """Whether the bytes are mostly dwords that point into the image (a
    jump table, a vtable, a callback table)."""
    if len(raw) < 8 or len(raw) % 4:
        return False
    vals = struct.unpack("<%dI" % (len(raw) // 4), raw)
    return sum(1 for v in vals if in_image(v)) >= 0.75 * len(vals)


def back_table(raw, lo, hi):
    """Whether the bytes start with a run of dwords that point into [lo, hi),
    the function before the gap (its switch's jump table), covering at
    least half of them."""
    run = 0
    for i in range(0, len(raw) - 3, 4):
        (v,) = struct.unpack_from("<I", raw, i)
        if not lo <= v < hi:
            break
        run += 1
    return run >= 2 and 8 * run >= len(raw)


def data_share(raw, in_image):
    """The share of the bytes a data pattern explains: dwords that point
    into the image (switch and callback tables; the best of the four byte
    phases), zero-terminated printable runs (strings), and bytes under 0x40
    in runs of 8 or more (a switch's index table, small enums). MSVC puts
    a switch's tables right after its function, unaligned, so a gap often
    holds a table of each kind back to back."""
    n = len(raw)
    if not n:
        return 0.0
    hit = bytearray(n)
    best = None
    for ph in range(4):
        cnt, marks = 0, []
        for i in range(ph, n - 3, 4):
            (v,) = struct.unpack_from("<I", raw, i)
            if in_image(v):
                cnt += 1
                marks.append(i)
        if best is None or cnt > best[0]:
            best = (cnt, marks)
    for i in best[1]:
        hit[i:i + 4] = b"\1\1\1\1"
    i = 0
    while i < n:
        j = i
        while j < n and (32 <= raw[j] < 127 or raw[j] in (9, 10, 13)):
            j += 1
        if j - i >= 4 and (j == n or raw[j] == 0):
            hit[i:j + 1] = b"\1" * (min(j + 1, n) - i)
            i = j + 1
            continue
        i = max(j, i + 1)
    i = 0
    while i < n:
        j = i
        while j < n and raw[j] < 0x40:
            j += 1
        if j - i >= 8:
            hit[i:j] = b"\1" * (j - i)
        i = max(j, i + 1)
    return sum(hit) / n


def _plausible_float(v):
    """A dword that reads as a float a game table would hold: zero, or a
    finite value with magnitude between about 1e-12 and 1e12. Addresses
    (0x0001xxxx-0x00FFxxxx) are denormal or tiny as floats and fail."""
    if v in (0, 0x80000000):
        return True
    e = (v >> 23) & 0xFF
    return 87 <= e <= 167


def _plausible_double(q):
    """A qword that reads as a double a math table would hold."""
    if q in (0, 1 << 63):
        return True
    e = (q >> 52) & 0x7FF
    return 983 <= e <= 1063


def _text_run(raw, i):
    """Length of a zero-terminated printable ASCII run at i (the NUL and
    zero padding to the next dword included), or 0."""
    n, j = len(raw), i
    while j < n and (32 <= raw[j] < 127 or raw[j] in (9, 10, 13)):
        j += 1
    if j - i < 4 or j >= n or raw[j] != 0:
        return 0
    j += 1
    while j < n and raw[j] == 0 and (j - i) % 4:
        j += 1
    return j - i


def _utf16_run(raw, i):
    """Length of a zero-terminated UTF-16LE run of printable ASCII
    characters at i (terminator included), or 0."""
    n, j = len(raw), i
    while j + 1 < n and 32 <= raw[j] < 127 and raw[j + 1] == 0:
        j += 2
    if (j - i) // 2 < 4 or j + 1 >= n or raw[j] or raw[j + 1]:
        return 0
    return j + 2 - i


_CS = None


def _reads_as_code(chunk, va):
    """Whether bytes decode as instructions through a ret or jmp with no
    opcode only data decodes to: x87 code (dd d8 dd d8 d9 ee c3) uses few
    byte values and would pass for a byte table."""
    global _CS
    if _CS is None:
        import capstone

        _CS = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    end, last = 0, None
    for insn in _CS.disasm(chunk, va):
        if insn.mnemonic in DATA_MNEMONICS:
            return False
        end = insn.address + insn.size - va
        last = insn.mnemonic
    # Every byte decodes and the last instruction ends the code (random
    # bytes seldom do both).
    return last in ("ret", "jmp") and end >= len(chunk) - 3


def segment(raw, a, in_image, in_code=None, func_starts=frozenset()):
    """Split a gap that is not code into typed data runs: [(start, end,
    method)]. method is a data kind (pointer table, code pointer table,
    function pointer table, switch index table, float table, integer
    table, string, UTF-16 string, fill) or None for bytes no detector
    explains. Each run is the longest one any detector takes at that
    position; a byte run right after a pointer table whose values are
    all below its entry count is that switch's index table."""
    out, i, n = [], 0, len(raw)
    last_ptrs = 0

    def dword(k):
        return struct.unpack_from("<I", raw, k)[0]

    def table_at(k):
        """Whether a pointer or float table starts at k: the byte and
        16-bit runs stop there instead of eating it."""
        if (a + k) % 4 or k + 8 > n:
            return False
        if in_image(dword(k)) and in_image(dword(k + 4)):
            return True
        return k + 12 <= n and all(_plausible_float(dword(q)) for q in (k, k + 4, k + 8)) and any(
            dword(q) for q in (k, k + 4, k + 8))

    while i < n:
        best = (0, None)
        # Fill: one byte value repeated.
        j = i
        while j < n and raw[j] == raw[i]:
            j += 1
        if j - i >= 4 and raw[i] in (0x00, 0xCC, 0x90, 0xFF):
            best = max(best, (j - i, "fill"))
        k = _text_run(raw, i)
        if k:
            best = max(best, (k, "string"))
        k = _utf16_run(raw, i)
        if k:
            best = max(best, (k, "UTF-16 string"))
        # Dword tables start 4-aligned (MSVC aligns them, a switch's table
        # after an alignment filler too); read off it, a pointer table's
        # bytes pass for floats.
        aligned = (a + i) % 4 == 0
        # Pointers into the image, two or more in a row.
        j = i
        while aligned and j + 4 <= n and in_image(dword(j)):
            j += 4
        if j - i >= 8:
            vals = [dword(k) for k in range(i, j, 4)]
            if func_starts and all(v in func_starts for v in vals):
                kind = "function pointer table"
            elif in_code and all(in_code(v) for v in vals):
                kind = "code pointer table"
            else:
                kind = "pointer table"
            best = max(best, (j - i, kind))
        if last_ptrs:
            j = i
            while j < n and raw[j] < last_ptrs:
                j += 1
            if j - i >= 4:
                best = max(best, (j - i, "switch index table"))
        # Floats, three or more aligned dwords (zero alone is fill).
        j = i
        while aligned and j + 4 <= n and _plausible_float(dword(j)):
            j += 4
        if j - i >= 12 and any(dword(k) not in (0, 0x80000000) for k in range(i, j, 4)):
            best = max(best, (j - i, "float table"))
        # Doubles (the C runtime's math constants), two or more, 8-aligned.
        j = i
        while (a + i) % 8 == 0 and j + 8 <= n and _plausible_double(struct.unpack_from("<Q", raw, j)[0]):
            j += 8
        # A float array's pairs read as doubles too (a float's top bits look
        # like a double's exponent); a double's low half is mantissa noise
        # or zero, seldom a float, so most low halves must not be one.
        lows = [dword(k) for k in range(i, j, 8)]
        floaty = sum(1 for v in lows if v and _plausible_float(v))
        if (j - i >= 16 and any(raw[k:k + 8] != bytes(8) for k in range(i, j, 8))
                and best[1] != "float table" and 2 * floaty < len(lows)):
            best = max(best, (j - i, "double table"))
        # Floats and small integers mixed (a struct array of both), four
        # or more dwords, when neither table alone takes the run.
        j = i
        while aligned and j + 4 <= n and (_plausible_float(dword(j)) or dword(j) < 0x10000
                                          or dword(j) >= 0xFFFF0000):
            j += 4
        if j - i >= 16 and j - i > best[0]:
            best = (j - i, "float and integer table")
        # Small integers (counts, enums, offsets), three or more dwords.
        j = i
        while aligned and j + 4 <= n and (dword(j) < 0x10000 or dword(j) >= 0xFFFF0000):
            j += 4
        if j - i >= 12:
            best = max(best, (j - i, "integer table"))
        j = i
        while aligned and j + 4 <= n and dword(j) in CRC32_TABLE:
            j += 4
        if j - i >= 16:
            best = max(best, (j - i, "CRC-32 table"))
        # 16-bit values (ADPCM step and index tables, audio and texture
        # parameters): 2-aligned, eight or more, each a small signed value
        # or the run sorted; only where no dword table starts (a pointer's
        # halves are small values too).
        j = i
        if (a + i) % 2 == 0 and not best[1]:
            hw = []
            while j + 2 <= n:
                if j > i and table_at(j):
                    break
                (h,) = struct.unpack_from("<H", raw, j)
                if not (h < 0x1000 or h >= 0xF000 or (hw and h >= hw[-1])):
                    break
                hw.append(h)
                j += 2
            if len(hw) >= 8 and len(set(hw)) > 1 and not _reads_as_code(raw[i:j], a + i):
                best = max(best, (j - i, "16-bit table"))
        # Small byte values in a run (an index or enum table whose switch
        # table is elsewhere): at least 8, under 0x40, few distinct.
        j = i
        while j < n and raw[j] < 0x40 and not (j > i and table_at(j)):
            j += 1
        if j - i >= 8 and len(set(raw[i:j])) <= 32 and not best[1] and not _reads_as_code(raw[i:j], a + i):
            best = (j - i, "byte table")
        # Any byte values, few distinct ones repeated (flag and mode
        # tables): at most 16 values, each used twice on average.
        if not best[1]:
            seen, j = set(), i
            while j < n and (raw[j] in seen or len(seen) < 16) and not (j > i and table_at(j)):
                seen.add(raw[j])
                j += 1
            k = j - i
            while k >= 8 and len(set(raw[i:i + k])) * 2 > k:
                k -= 1
            if k >= 8 and not _reads_as_code(raw[i:i + k], a + i):
                best = (k, "byte table")
        length, kind = best
        if not kind:
            # Unexplained. If code starts here, step a whole instruction:
            # one byte at a time lands mid-instruction, where code's bytes
            # no longer decode and pass for a table.
            step = 1
            f = next((f for f in FILLERS if raw.startswith(f, i)), None)
            if f and table_at(i + len(f)):
                # An alignment filler before a table, mid-gap.
                out.append((a + i, a + i + len(f), "fill"))
                last_ptrs = 0
                i += len(f)
                continue
            if _reads_as_code(raw[i:], a + i):
                step = next(iter(_CS.disasm(raw[i:i + 16], a + i))).size
            if out and out[-1][2] is None and out[-1][1] == a + i:
                out[-1] = (out[-1][0], a + i + step, None)
            else:
                out.append((a + i, a + i + step, None))
            i += step
            continue
        last_ptrs = length // 4 if kind.endswith("pointer table") else (last_ptrs if kind == "fill" else 0)
        out.append((a + i, a + i + length, kind))
        i += length
    return out


def typed_pieces(raw, a, in_image, in_code=None, func_starts=frozenset(), why=""):
    """segment(), then the verdict on what no detector explains: a run of
    at most 7 bytes between typed runs is a struct's other fields (data,
    "short fields"); anything longer is residue (kind "unknown") with
    why. [(start, end, kind, method)]."""
    segs = segment(raw, a, in_image, in_code, func_starts)
    typed = sum(e - s for s, e, k in segs if k)
    out = []
    for idx, (s0, e0, k) in enumerate(segs):
        if k:
            out.append((s0, e0, "padding" if k == "fill" else "data", k))
        elif all(c in PAD_BYTES for c in raw[s0 - a:e0 - a]):
            # Padding bytes the aligned table reads gave back at an edge.
            out.append((s0, e0, "padding", "fill"))
        elif e0 - s0 <= 7 and typed >= 0.75 * len(raw) and len(segs) > 1:
            out.append((s0, e0, "data", "short fields"))
        else:
            out.append((s0, e0, "unknown", why or residue_why(raw[s0 - a:e0 - a])))
    return out


def residue_why(raw):
    """Why no detector took these bytes, from what they look like."""
    n = len(raw)
    distinct = len(set(raw))
    if n >= 16 and distinct * 4 >= n * 3:
        return "high-entropy bytes (%d distinct in %d): a hash, key or packed table" % (distinct, n)
    if n < 8:
        return "%d bytes between typed runs: too short to type" % n
    return "mixed values (%d distinct in %d bytes): no table, string or fill pattern" % (distinct, n)


def sweep(cs, raw, va):
    """Linear sweep: (ok, instructions, why). ok when every byte up to the
    last terminator decodes, with no opcode only data decodes to, and the
    region ends in a ret or an unconditional jmp (or padding after one)."""
    n, end, last = 0, 0, None
    for insn in cs.disasm(raw, va):
        if insn.mnemonic in DATA_MNEMONICS:
            return False, n, "data opcode %s at 0x%08X" % (insn.mnemonic, insn.address)
        n += 1
        last = insn.mnemonic
        end = insn.address + insn.size - va
    if end < len(raw):
        return False, n, "undecodable at 0x%08X" % (va + end)
    if last == "call" and n >= 4:
        # A call to a function that does not return (an abort, a fatal
        # error) ends a function too.
        return True, n, "ends in a call"
    if last not in ("ret", "jmp"):
        return False, n, "falls through (%s)" % last
    return True, n, ""


def classify(cs, a, raw, ctx, tail=b"", prev=None):
    """(kind, method, detail) of one padding-stripped gap. `tail` is the
    padding stripped after it: a table's last pointer may end in a zero
    byte. `prev` is the [start, end) of the function before the gap."""
    if a in ctx["strings"] or is_text(raw):
        return "data", "string", ""
    whole = raw + tail[: -len(raw) % 4]
    if prev and back_table(whole, prev[0], max(prev[1], a)):
        return "data", "jump table of the function before", ""
    if pointer_run(whole, ctx["in_image"]):
        return "data", "pointer table", ""
    share = max(data_share(raw, ctx["in_image"]), data_share(whole, ctx["in_image"]))
    if share >= 0.8:
        return "data", "tables and strings", "%.0f%% explained" % (100 * share)
    # A last instruction may end in zero bytes stripped as padding (ret 4
    # is c2 04 00, a call's rel32 00 00): put back as few as complete it.
    # Code may also run on into the next function (a shared entry).
    for k in range(0, min(3, len(tail)) + 1):
        ok2, n2, why2 = sweep(cs, raw + tail[:k], a)
        if not ok2 and why2.startswith("falls through") and a + len(raw) + k in ctx.get("func_starts", ()):
            ok2, why2 = True, "falls into the function after"
        if k == 0:
            ok, n, why = ok2, n2, why2
        if ok2:
            ok, n, why = ok2, n2, why2
            break
    refs = []
    if a in ctx["ghidra"]:
        refs.append("ghidra function start")
    if a in ctx["data_refs"]:
        refs.append("referenced from data")
    if any(raw.startswith(p) for p in PROLOGUES):
        refs.append("prologue")
    if ok:
        return "code", "linear sweep" + ("; " + ", ".join(refs) if refs else ""), (
            "%d insns" % n + ("; " + why if why else ""))
    if refs:
        return "unknown", ", ".join(refs), why
    if set(raw) <= PAD_BYTES | {0xFF}:
        return "padding", "fill", ""
    if len(raw) % 4 == 0 and len(raw) <= 64:
        return "data", "constants", why
    return "unknown", "", why


def data_refs(sections, code_names, in_code):
    """Code addresses some dword in a non-code section names."""
    out = set()
    for name, _va, _vs, raw in sections:
        if name in code_names:
            continue
        for (v,) in struct.iter_unpack("<I", raw[: len(raw) // 4 * 4]):
            if in_code(v):
                out.add(v)
    return out


def gen_index(gen):
    """({va: identifier} from the dispatch table, the identifiers gen
    defines, Counter of RECOMP_UNIMPL mnemonics, every loc_ label (an
    address some translated body reaches), and {identifier: Counter} of
    the RECOMP_UNIMPL mnemonics in each function)."""
    dispatch, defs, unimpl, sites, labels = {}, set(), Counter(), set(), set()
    per_func = {}
    for path in sorted(glob.glob(os.path.join(gen, "*.c"))):
        with open(path, errors="replace") as f:
            text = f.read()
        if os.path.basename(path) == "recomp_dispatch.c":
            for m in DISPATCH.finditer(text):
                dispatch[int(m.group(1), 16)] = m.group(2)
            continue
        found = [(m.start(), m.group(1)) for m in DEF.finditer(text)]
        defs.update(name for _, name in found)
        offsets = [o for o, _ in found]
        labels.update(int(h, 16) for h in LABEL.findall(text))
        for m in UNIMPL.finditer(text):
            site = int(m.group(2), 16)
            if site not in sites:
                sites.add(site)
                mn = m.group(1).split()[0]
                unimpl[mn] += 1
                k = bisect.bisect_right(offsets, m.start()) - 1
                if k >= 0:
                    per_func.setdefault(found[k][1], Counter())[mn] += 1
    return dispatch, defs, unimpl, labels, per_func


def translated_spans(cs, a, raw, labels):
    """Split a gap that holds gen labels: [(start, end, translated)]. A
    label translates from itself to the next ret or jmp (a switch case, a
    block past its function's recorded end); the bytes around are left to
    the classifier."""
    out, at, end = [], a, a + len(raw)
    i = bisect.bisect_left(labels, a)
    while i < len(labels) and labels[i] < end:
        lab = labels[i]
        if lab < at:
            i += 1
            continue
        stop = lab
        for insn in cs.disasm(raw[lab - a:], lab):
            if insn.mnemonic in DATA_MNEMONICS:
                break
            stop = insn.address + insn.size
            if insn.mnemonic in ("ret", "jmp"):
                break
        if lab > at:
            out.append((at, lab, False))
        out.append((lab, max(stop, lab + 1), True))
        at = max(stop, lab + 1)
        i += 1
    if at < end:
        out.append((at, end, False))
    return out


def icall_misses(dirs, max_bytes=64 << 20):
    """{va: count} of the dispatch misses logged under dirs (*.log, *.err,
    *.txt, files up to max_bytes)."""
    out = Counter()
    for d in dirs:
        for dp, _, fs in os.walk(d):
            for f in fs:
                if not f.endswith((".log", ".err", ".txt")):
                    continue
                p = os.path.join(dp, f)
                try:
                    if os.path.getsize(p) > max_bytes:
                        continue
                    with open(p, "rb") as h:
                        for m in ICALL.finditer(h.read()):
                            out[int(m.group(1), 16)] += 1
                except OSError:
                    continue
    return out


def not_function_starts(paths):
    """The starts of "not_function" seed entries in the seed files."""
    out = set()
    for p in paths:
        if os.path.isfile(p):
            with open(p) as f:
                for e in json.load(f):
                    if isinstance(e, dict) and e.get("not_function") and "start" in e:
                        out.add(int(e["start"], 16))
    return out


def ghidra_labels(path):
    """{va: name} of a Ghidra export's symbols.json (the naming project's
    export): its labels type the bytes Ghidra's analysis reached (s_ and
    u_ strings, DAT_ data, PTR_ pointers, switchdataD_ tables, LAB_ code,
    FUN_ functions)."""
    out = {}
    if path and os.path.isfile(path):
        with open(path) as f:
            for e in json.load(f):
                try:
                    va = int(str(e.get("address")), 16)
                except ValueError:
                    continue
                if e.get("namespace") != "<EXTERNAL>":
                    out.setdefault(va, e.get("name", ""))
    return out


GHIDRA_DATA = frozenset(("DAT", "PTR", "s", "u", "switchdataD", "BYTE", "WORD", "DWORD", "FLOAT", "DOUBLE"))


def ghidra_says(labels, sorted_vas, a, b):
    """Ghidra's view of [a, b): the label kinds inside it, as text."""
    i = bisect.bisect_left(sorted_vas, a)
    kinds = Counter()
    while i < len(sorted_vas) and sorted_vas[i] < b:
        name = labels[sorted_vas[i]]
        kinds[name.split("_")[0] if "_" in name else name] += 1
        i += 1
    return ", ".join("%s %d" % kv for kv in kinds.most_common(4))


def xrefs(sections, a, b, limit=8):
    """Places a dword anywhere in the image (any alignment) points into
    [a, b), as "section+offset": the XBE has no relocations, so this is
    the full-image scan."""
    out = []
    highs = {(v >> 16) for v in range(a, b, 0x8000)} | {((b - 1) >> 16)}
    for name, va, _vs, raw in sections:
        for h in highs:
            pat = struct.pack("<H", h)
            i = raw.find(pat, 2)
            while i >= 0:
                (v,) = struct.unpack_from("<I", raw, i - 2)
                if a <= v < b:
                    out.append("%s+0x%X" % (name, i - 2))
                    if len(out) >= limit:
                        return out
                i = raw.find(pat, i + 1)
    return out


def library_functions(paths):
    """VAs of the functions in imported symbol maps (xdklib's and xbsdb's
    TOML)."""
    import tomllib

    out = set()
    for p in paths or ():
        with open(p, "rb") as f:
            for e in tomllib.load(f).get("symbol", []):
                if e.get("kind") == "function" and isinstance(e.get("addr"), int):
                    out.add(e["addr"])
    return out


def library_blocks(code, spans, lib_vas, main=".text", bridge=8):
    """[(section, lo, hi, functions)]: per code section with library hits,
    the whole section; in the main section, each run of library functions
    from the first's start to the end of the last's span, a run going on
    across at most `bridge` other function starts (a library's statics and
    ties no import names). The game's own code shares .text with the C
    runtime and the D3DX helpers it links, so one first-to-last block would
    take the game in too."""
    out = []
    for name, va, size in code:
        hits = sorted(v for v in lib_vas if va <= v < va + size)
        if not hits:
            continue
        if name != main:
            out.append((name, va, va + size, len(hits)))
            continue
        lib = set(hits)
        run, gap = [], 0
        for v in sorted(set(spans) | lib):
            if not va <= v < va + size:
                continue
            if v in lib:
                run.append(v)
                gap = 0
                continue
            gap += 1
            if run and gap > bridge:
                out.append(_run_block(name, run, spans, va + size))
                run = []
        if run:
            out.append(_run_block(name, run, spans, va + size))
    return out


def _run_block(name, run, spans, end):
    hi = max(spans.get(v, (v, v + 1))[1] for v in run)
    return (name, run[0], min(hi, end), len(run))


def measure(root, gen=None, logs=(), ghidra_functions=None, seeds=None, ghidra_symbols=None,
            library_symbols=()):
    import capstone

    ana = os.path.join(root, "analysis")
    gen = gen or os.path.join(root, "src", "recomp", "gen")
    with open(os.path.join(ana, "disasm", "summary.json")) as f:
        summary = json.load(f)
    with open(os.path.join(ana, "disasm", "functions.json")) as f:
        funcs = json.load(f)
    xbe = summary.get("binary") or os.path.join(root, "game_files", "default.xbe")
    if not os.path.isfile(xbe):
        xbe = os.path.join(root, "game_files", "default.xbe")
    base, sections = read_xbe(xbe)
    secs = {s[0]: s for s in sections}
    # A section the disassembler found no function in is data the XBE
    # flags executable (models, maps, DSP microcode): counted apart.
    code = [(s["name"], int(s["va"], 16), s["size"]) for s in summary["sections_analyzed"]
            if s.get("functions")]
    exec_data = sorted((s["name"], s["size"]) for s in summary["sections_analyzed"]
                       if not s.get("functions"))
    code_names = {c[0] for c in code}
    # Game asset sections (models, maps) hold any dword by chance: no xrefs.
    exec_names = {n for n, _ in exec_data}
    code_iv = sorted((va, va + size) for _, va, size in code)
    image_hi = max(va + vs for _, va, vs, _ in sections)

    def in_code(v):
        i = bisect.bisect_right(code_iv, (v, 1 << 33)) - 1
        return i >= 0 and code_iv[i][0] <= v < code_iv[i][1]

    def in_image(v):
        return base + 0x1000 <= v < image_hi

    dispatch, defs, unimpl, labels, unimpl_by_func = gen_index(gen)
    label_list = sorted(labels)
    starts = {int(f["start"], 16): f for f in funcs}
    lifted = {va for va, ident in dispatch.items() if ident in defs or ident + "_gen" in defs}
    # Replaced: the table points at a hand-written function and gen has no
    # body for it. Wrapped: hand-written, around gen's sub_X_gen body.
    by_hand = {va for va, ident in dispatch.items() if ident not in defs and ident + "_gen" not in defs}
    wrapped = {va for va, ident in dispatch.items() if ident not in defs and ident + "_gen" in defs}
    # Suspect: a lift with an opcode only data decodes to. Counted apart
    # from the translated bytes, functions and instructions.
    ident_va = {ident: va for va, ident in dispatch.items()}
    for ident in list(unimpl_by_func):
        if ident.endswith("_gen") and ident not in ident_va:
            unimpl_by_func[ident[:-4]] = unimpl_by_func.pop(ident)
    suspect = {ident_va[i] for i, c in unimpl_by_func.items()
               if i in ident_va and any(mn in DATA_MNEMONICS for mn in c)} & set(starts)
    good = lifted - suspect
    # A "not_function" seed names bytes that are no function; a span the
    # analysis grew over them (a tail-jump alias closure) stops there.
    not_funcs = sorted(not_function_starts(seeds or ()))

    def span(f):
        s0, e0 = int(f["start"], 16), int(f["end"], 16)
        k = bisect.bisect_right(not_funcs, s0)
        if k < len(not_funcs) and not_funcs[k] < e0:
            e0 = not_funcs[k]
        return s0, e0

    spans = {int(f["start"], 16): span(f) for f in funcs}
    capped = sum(int(f["end"], 16) - spans[int(f["start"], 16)][1] for f in funcs)
    iv_all = merge(spans.values())
    iv_lifted = merge(sp for va, sp in spans.items() if va in good)
    iv_suspect = merge(sp for va, sp in spans.items() if va in suspect)
    total = sum(size for _, _, size in code)
    cov_all = sum(b - a for a, b in iv_all)
    cov_lifted = sum(b - a for a, b in iv_lifted)
    insns = sum(f.get("num_instructions", 0) for f in funcs)
    insns_lifted = sum(f.get("num_instructions", 0) for va, f in starts.items() if va in good)
    func_starts = sorted(starts)
    # Gaps, per code section.
    with open(os.path.join(ana, "disasm", "strings.json")) as f:
        strings = {int(s["address"], 16) for s in json.load(f)}
    ghidra = set()
    if ghidra_functions and os.path.isfile(ghidra_functions):
        with open(ghidra_functions) as f:
            for e in json.load(f):
                a = e.get("address") or e.get("entry")
                if a:
                    ghidra.add(int(str(a), 16))
    ctx = {"strings": strings, "in_image": in_image, "ghidra": ghidra,
           "data_refs": data_refs(sections, code_names, in_code), "func_starts": frozenset(starts)}
    cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    regions = []
    by_kind = Counter()
    fstarts = frozenset(starts)
    glabels = ghidra_labels(ghidra_symbols)
    gvas = sorted(glabels)

    def add(sec, p0, p1, kind, method, detail):
        if regions and regions[-1]["kind"] == kind == "unknown" and regions[-1]["end"] == "0x%08X" % p0:
            r = regions[-1]
            r["end"] = "0x%08X" % p1
            r["size"] += p1 - p0
        else:
            regions.append({"start": "0x%08X" % p0, "end": "0x%08X" % p1, "section": sec,
                            "size": p1 - p0, "kind": kind, "method": method, "detail": detail})
        by_kind[kind] += p1 - p0
    for name, va, size in code:
        s = secs.get(name)
        if s is None:
            continue
        for a, b in gaps(va, va + size, iv_all):
            raw = s[3][a - s[1]:b - s[1]]
            st = strip_padding(raw, a)
            if st is None:
                by_kind["padding"] += b - a
                continue
            by_kind["padding"] += (st[0] - a) + (b - st[1])
            k = bisect.bisect_left(func_starts, a) - 1
            prev = None
            if k >= 0:
                pf = starts[func_starts[k]]
                prev = (int(pf["start"], 16), int(pf["end"], 16))
            raw2 = s[3][st[0] - s[1]:st[1] - s[1]]
            for p0, p1, tr in translated_spans(cs, st[0], raw2, label_list):
                if tr:
                    # A translated body branches here (a switch case or a
                    # block past the function's recorded end).
                    kind, method, detail = "translated", "gen label in a function body", "loc_%08X" % p0
                else:
                    piece = s[3][p0 - s[1]:p1 - s[1]]
                    tail = s[3][p1 - s[1]:b - s[1]] if p1 == st[1] else b""
                    kind, method, detail = classify(cs, p0, piece, ctx, tail, prev)
                    if kind == "unknown" or method in ("tables and strings", "constants"):
                        # Type what the coarse rules left whole or unexplained.
                        why = method + ("; " if method and detail else "") + detail if kind == "unknown" else ""
                        # Give back the padding strip's bytes up to dword
                        # alignment: a table's first pointer may start with
                        # 90 or CC, its last end in 00.
                        t0, t1 = p0, p1
                        if t0 % 4 and t0 - t0 % 4 >= a:
                            t0 -= t0 % 4
                        if t1 % 4 and t1 + (-t1) % 4 <= b and p1 == st[1]:
                            t1 += (-t1) % 4
                        by_kind["padding"] -= (p0 - t0) + (t1 - p1)
                        piece = s[3][t0 - s[1]:t1 - s[1]]
                        pieces = typed_pieces(piece, t0, in_image, in_code, fstarts)
                        if len(pieces) == 1 and pieces[0][2] == "unknown" and why:
                            # The whole gap is residue: the classifier's reason fits.
                            by_kind["padding"] += (p0 - t0) + (t1 - p1)
                            pieces = [(p0, p1, "unknown", why)]
                        for q0, q1, k2, m2 in pieces:
                            if k2 == "unknown":
                                add(name, q0, q1, k2, "", m2)
                            else:
                                add(name, q0, q1, k2, m2, "")
                        continue
                add(name, p0, p1, kind, method, detail)
    for r in regions:
        if r["kind"] == "code":
            a0, b0 = int(r["start"], 16), int(r["end"], 16)
            sec = secs[r["section"]]
            r["entries"] = entry_boundaries(cs, sec[3][a0 - sec[1]:b0 - sec[1]], a0)
    # Residue evidence: who points in, and what Ghidra made of it. A run
    # Ghidra's analysis labelled only as data (DAT_, PTR_, s_, u_,
    # switchdataD_: code reads it as data) and never as code is data.
    for r in regions:
        if r["kind"] != "unknown":
            continue
        a0, b0 = int(r["start"], 16), int(r["end"], 16)
        r["xrefs"] = xrefs([x for x in sections if x[0] not in exec_names], a0, b0)
        r["ghidra"] = ghidra_says(glabels, gvas, a0, b0) if glabels else ""
        kinds = {k.split()[0] for k in r["ghidra"].split(", ") if k}
        if kinds and kinds <= GHIDRA_DATA:
            r["kind"], r["method"] = "data", "referenced as data (Ghidra)"
            by_kind["unknown"] -= r["size"]
            by_kind["data"] += r["size"]
    # XDK library blocks: residue inside one is the library's, not the game's.
    blocks = library_blocks(code, spans, library_functions(library_symbols))
    for r in regions:
        a0 = int(r["start"], 16)
        for sec, lo, hi, _n in blocks:
            if sec == r["section"] and lo <= a0 < hi:
                r["library"] = "XDK block %s 0x%08X-0x%08X" % (sec, lo, hi)
    # Per section: every byte in exactly one class.
    per_section = {}
    for name, va, size in code:
        def inside(iv, lo=va, hi=va + size):
            return sum(max(0, min(b0, hi) - max(a0, lo)) for a0, b0 in iv)

        row = Counter()
        # Overlapping functions: a byte a translated function holds is
        # translated even when a suspect one holds it too.
        row["translated"] = inside(iv_lifted)
        row["suspect lift"] = inside(merge(iv_lifted + iv_suspect)) - row["translated"]
        row["function, not translated"] = inside(iv_all) - inside(merge(iv_lifted + iv_suspect))
        per_section[name] = row
    for r in regions:
        row = per_section[r["section"]]
        k = r["kind"]
        key = ("data: " + r["method"]) if k == "data" else {
            "translated": "translated", "padding": "padding", "code": "code, not seeded",
            "unknown": "residue"}[k]
        row[key] += r["size"]
    # Padding stripped from gap ends is not a region: it is what is left.
    stripped = by_kind["padding"] - sum(r["size"] for r in regions if r["kind"] == "padding")
    for name, va, size in code:
        row = per_section[name]
        row["padding"] += size - sum(row.values())
    booked = sum(sum(r.values()) for r in per_section.values())
    padding_regions = sum(r["size"] for r in regions if r["kind"] == "padding")
    assert booked == total and sum(r["padding"] for r in per_section.values()) == stripped + padding_regions, (
        "the classes must cover every byte once")
    # Indirect targets and runtime misses.
    methods = Counter(f.get("detection_method", "?") for f in funcs)
    found_indirect = sum(methods[m] for m in INDIRECT_METHODS)
    misses = icall_misses(logs) if logs else Counter()
    miss_code = {va: n for va, n in misses.items() if in_code(va)}
    observed = 0
    if seeds:
        for p in seeds:
            if os.path.isfile(p):
                with open(p) as f:
                    observed += sum(1 for e in json.load(f) if isinstance(e, dict) and e.get("observed"))
    rs = {}
    p = os.path.join(ana, "recomp", "summary.json")
    if os.path.isfile(p):
        with open(p) as f:
            rs = json.load(f)
    return {
        "code_bytes": total,
        "code_sections": [c[0] for c in code],
        "exec_data_sections": len(exec_data),
        "exec_data_bytes": sum(n for _, n in exec_data),
        "covered_bytes": cov_all,
        "lifted_bytes": cov_lifted + by_kind.get("translated", 0),
        "lifted_function_bytes": cov_lifted,
        "functions": len(funcs),
        "functions_lifted": len(good & set(starts)),
        "functions_suspect": sorted("0x%08X" % va for va in suspect),
        "suspect_bytes": sum(b - a for a, b in iv_suspect),
        "unimpl_by_function": {
            ("0x%08X %s" % (ident_va[i], i) if i in ident_va else i): {
                "sites": sum(c.values()), "suspect": ident_va.get(i) in suspect, "mnemonics": dict(c.most_common())}
            for i, c in sorted(unimpl_by_func.items(), key=lambda kv: -sum(kv[1].values()))},
        "functions_by_hand": len(by_hand),
        "functions_wrapped": len(wrapped),
        "instructions": insns,
        "instructions_lifted": insns_lifted,
        "gap_bytes": dict(by_kind),
        "per_section": {k: dict(v) for k, v in per_section.items()},
        "capped_span_bytes": capped,
        "functions_not_translated": [
            "0x%08X %s (%d bytes%s)" % (va, starts[va].get("name", ""), spans[va][1] - va,
                                        ", replaced by hand" if va in by_hand else "")
            for va in sorted(set(starts) - lifted - suspect)],
        "residue": [r for r in regions if r["kind"] == "unknown"],
        "library_blocks": [
            {"section": sec, "start": "0x%08X" % lo, "end": "0x%08X" % hi, "functions": n,
             "residue_bytes": sum(r["size"] for r in regions if r["kind"] == "unknown"
                                  and r["section"] == sec and lo <= int(r["start"], 16) < hi)}
            for sec, lo, hi, n in blocks],
        "regions": regions,
        "unimpl": dict(unimpl.most_common()),
        "unimpl_sites": sum(unimpl.values()),
        "unimpl_sites_suspect": sum(sum(c.values()) for i, c in unimpl_by_func.items()
                                    if ident_va.get(i) in suspect),
        "unresolved_stubs": rs.get("unresolved_stubs"),
        "indirect_found": found_indirect,
        "indirect_by_method": {m: methods[m] for m in INDIRECT_METHODS if methods[m]},
        "observed_seeds": observed,
        "icall_misses": {"0x%08X" % va: n for va, n in sorted(miss_code.items())},
        "icall_misses_now_functions": sum(1 for va in miss_code if va in starts),
    }


def entry_boundaries(cs, raw, a):
    """Where entries start in a gap that decodes as code: its start, and
    each instruction after a ret or jmp (a seed's body stops at its first
    terminator, so the C runtime's chains of small entries need one seed
    each). A boundary some earlier branch in the gap targets is a label
    of the entry before, not an entry, and is left out."""
    out, targets = [a], set()
    after_term = False
    for insn in cs.disasm(raw, a):
        if after_term and insn.address not in targets:
            out.append(insn.address)
        after_term = insn.mnemonic in ("ret", "jmp")
        if insn.mnemonic.startswith("j") and insn.op_str.startswith("0x"):
            targets.add(int(insn.op_str, 16))
    return out


def seeds_for(regions, item=""):
    """Seed rows for every entry in the gaps classified as code."""
    rows = []
    for r in regions:
        if r["kind"] != "code":
            continue
        for va in r.get("entries") or [int(r["start"], 16)]:
            rows.append({"start": "0x%08X" % va, "source": "translation coverage %s: %s (%s)%s; no static caller "
                         "(a table may still reach it)" % (r["section"], r["method"], r["detail"],
                                                           "; " + item if item else "")})
    return rows


def pct(a, b):
    return 0.0 if not b else 100.0 * a / b


def table(m):
    g = m["gap_bytes"]
    rows = [
        ("code sections (bytes)", "%d in %d" % (m["code_bytes"], len(m["code_sections"])), "100"),
        ("inside a function", "%d" % m["covered_bytes"], "%.2f" % pct(m["covered_bytes"], m["code_bytes"])),
        ("translated (functions and bodies past their end)", "%d" % m["lifted_bytes"], "%.2f" % pct(m["lifted_bytes"], m["code_bytes"])),
    ]
    rows.insert(3, ("inside a translated body past its recorded end", "%d" % g.get("translated", 0),
                    "%.2f" % pct(g.get("translated", 0), m["code_bytes"])))
    for k in ("padding", "data", "code", "unknown"):
        rows.append(("gap: %s" % k, "%d" % g.get(k, 0), "%.2f" % pct(g.get(k, 0), m["code_bytes"])))
    rows += [
        ("functions (translated / found)", "%d / %d" % (m["functions_lifted"], m["functions"]), ""),
        ("instructions in translated functions", "%d / %d" % (m["instructions_lifted"], m["instructions"]),
         "%.2f" % pct(m["instructions_lifted"], m["instructions"])),
        ("suspect lifts: data opcodes (functions)", "%d (%d)" % (m["suspect_bytes"], len(m["functions_suspect"])),
         "%.2f" % pct(m["suspect_bytes"], m["code_bytes"])),
        ("RECOMP_UNIMPL sites (in suspect lifts)", "%d (%d)" % (m["unimpl_sites"], m["unimpl_sites_suspect"]), ""),
        ("RECOMP_UNIMPL by function", ", ".join(
            "%s %d" % (k.split()[-1], v["sites"]) for k, v in list(m["unimpl_by_function"].items())[:6]), ""),
        ("unresolved stubs", "%s" % m["unresolved_stubs"], ""),
        ("replaced by hand / wrapped", "%d / %d" % (m["functions_by_hand"], m["functions_wrapped"]), ""),
        ("indirect targets found by analysis", "%d" % m["indirect_found"], ""),
        ("seeds seen at runtime (observed)", "%d" % m["observed_seeds"], ""),
        ("residue: bytes no rule explains (entries)", "%d (%d)" % (g.get("unknown", 0), len(m["residue"])),
         "%.3f" % pct(g.get("unknown", 0), m["code_bytes"])),
        ("residue inside XDK library blocks", "%d" % sum(b["residue_bytes"] for b in m.get("library_blocks", [])),
         "%.3f" % pct(sum(b["residue_bytes"] for b in m.get("library_blocks", [])), m["code_bytes"])),
        ("function spans cut at not_function starts", "%d" % m["capped_span_bytes"], ""),
        ("executable-flagged data sections, no code", "%d in %d" % (m["exec_data_bytes"], m["exec_data_sections"]), ""),
        ("dispatch misses in logs (now functions)", "%d (%d)" % (len(m["icall_misses"]), m["icall_misses_now_functions"]), ""),
    ]
    out = ["| measure | value | % of code |", "|---|---:|---:|"]
    out += ["| %s | %s | %s |" % r for r in rows]
    return "\n".join(out)


SECTION_ORDER = ("translated", "suspect lift", "function, not translated", "code, not seeded",
                 "padding", "residue")


def section_table(m):
    """Every byte of each code section in one class: rows are sections,
    columns the classes (data kinds folded into one column, listed after)."""
    cols = list(SECTION_ORDER[:5]) + ["data", "residue"]
    out = ["| section | bytes | " + " | ".join(cols) + " |", "|---|---:|" + "---:|" * len(cols)]
    tot = Counter()
    for name, row in m["per_section"].items():
        size = sum(row.values())
        data = sum(v for k, v in row.items() if k.startswith("data: "))
        vals = [row.get(c, 0) for c in cols[:5]] + [data, row.get("residue", 0)]
        tot.update(dict(zip(cols, vals)))
        tot["bytes"] += size
        out.append("| %s | %d | %s |" % (name, size, " | ".join(
            "%d (%.2f%%)" % (v, pct(v, size)) if v else "0" for v in vals)))
    out.append("| **all** | %d | %s |" % (tot["bytes"], " | ".join(
        "%d (%.2f%%)" % (tot[c], pct(tot[c], tot["bytes"])) for c in cols)))
    kinds = Counter()
    for row in m["per_section"].values():
        for k, v in row.items():
            if k.startswith("data: "):
                kinds[k[6:]] += v
    out += ["", "| data kind | bytes |", "|---|---:|"]
    out += ["| %s | %d |" % kv for kv in kinds.most_common()]
    return "\n".join(out)


def residue_md(m, root):
    """The residue list: each run of bytes no rule explains, with its best
    guess and why it is unresolved."""
    out = ["# Translation coverage residue: %s" % os.path.basename(os.path.abspath(root)), "",
           "Bytes in the code sections that are not translated, not a function, not padding",
           "and not typed data (`python -m tools.translation_coverage`). %d bytes in %d runs." % (
               sum(r["size"] for r in m["residue"]), len(m["residue"])), "",
           "| address | size | section | best guess | why unresolved | pointed at from | Ghidra |",
           "|---|---:|---|---|---|---|---|"]
    for r in sorted(m["residue"], key=lambda r: -r["size"]):
        out.append("| %s | %d | %s | %s | %s | %s | %s |" % (
            r["start"], r["size"], r["section"], residue_guess(r), r["detail"] or "-",
            ", ".join(r.get("xrefs", [])[:3]) or "-", r.get("ghidra") or "-"))
    code = [r for r in m["regions"] if r["kind"] == "code"]
    out += ["", "## Code not seeded", "",
            "Gaps that decode as code but are no function yet (seed candidates; a seed that",
            "would change an existing body stays out, see the spec).", "",
            "| address | size | section | how |", "|---|---:|---|---|"]
    out += ["| %s | %d | %s | %s |" % (r["start"], r["size"], r["section"],
                                       (r["method"] + "; " + r["detail"]).strip("; ")) for r in code] or ["| - | | | |"]
    blocks = m.get("library_blocks", [])
    if blocks:
        out += ["", "## XDK library blocks", "",
                "Ranges known to be XDK library from the imported XDK names (xdklib, xbsdb)",
                "(`--library-symbols`): residue inside is the library's, not the game's.", "",
                "| section | range | library functions found | residue bytes |", "|---|---|---:|---:|"]
        out += ["| %s | %s-%s | %d | %d |" % (b["section"], b["start"], b["end"], b["functions"],
                                             b["residue_bytes"]) for b in blocks]
    out += ["", "## Functions found, not translated", ""]
    out += ["- %s" % f for f in m.get("functions_not_translated", [])] or ["- none"]
    return "\n".join(out) + "\n"


def residue_guess(r):
    if r.get("library"):
        return "XDK library (%s)" % r["library"]
    d, gh = r["detail"] or "", r.get("ghidra") or ""
    if "prologue" in d or "ghidra function start" in d or gh.startswith(("FUN", "LAB")):
        return "code fragment"
    if "data opcode" in d or "undecodable" in d:
        return "data"
    if "falls through" in d:
        return "code tail or data"
    if d.startswith(("mixed values", "high-entropy")):
        return "data (struct fields between tables)"
    if "too short" in d:
        return "data or alignment"
    return "unknown"
