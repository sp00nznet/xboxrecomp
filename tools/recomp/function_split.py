"""Split a huge generated function into chunk functions (--split-functions).

MSVC's optimiser takes time that grows much faster than a function's size,
and above an internal limit it does not optimise the function at all. The
translator's output for an engine's largest functions is past that limit
(docs/technical/function-splitting.md). This pass rewrites one translated
function, as C text, into

    struct sub_X_st { uint32_t next; <every local of the prologue> };
    void sub_X(void) { <prologue>; struct sub_X_st _st = {entry, locals};
                       while (_st.next) switch (_st.next >> 16) { ...chunk calls } }
    static void sub_X_cK(struct sub_X_st *_s) { locals in; switch to entry; body }

A jump to a label in another chunk stores the locals back, sets `next` to
that label's entry and returns to the dispatcher. `next` is cleared on entry
to a chunk, so a bare `return;` in the body still ends the guest function.
Every function stays `void name(void)`.

Exactness: the state a cut can strand is guest state (globals, untouched),
the prologue's function-scope locals (carried in the struct) and
block-scoped temporaries (cuts only fall between top-level statements, so
none spans one). What would break that holds for a whole function, not a
position, and leaves the function whole: setjmp (its jmp_buf would hold a
chunk's dead frame), a local's address used other than as a call argument,
or a declaration in the body at function level.
"""
import re
from collections.abc import Callable

LABEL =re.compile(r"^([A-Za-z_]\w*):(?!:)")
GOTO = re.compile(r"\bgoto\s+([A-Za-z_]\w*)\s*;")
HEAD = re.compile(r"^void ([A-Za-z_]\w*)\(void\)$")
TYPES = r"(?:u?int(?:8|16|32|64)_t|int|unsigned|double|float)"
DECL = re.compile(rf"^\s*({TYPES})\s+(.*);\s*$")
BODY_DECL = re.compile(rf"^\s*(?:static\s+|const\s+|volatile\s+)*{TYPES}\b[\s*]+[A-Za-z_]")
CODE_PARTS = re.compile(r'(/\*.*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\')')
ELSE = re.compile(r"else\b")

# A chunk ID is (chunk index + 1) << 16 | entry index within the chunk.
CHUNK_SHIFT = 16


def _code_only(line: str) -> str:
    """The line with comments and string literals blanked out."""
    return CODE_PARTS.sub(lambda m: " " * len(m.group(0)), line)


def _sub_code(pattern: re.Pattern[str],
              repl: str | Callable[[re.Match[str]], str], line: str) -> str:
    """re.sub over the code of a line, leaving comments and strings alone."""
    out: list[str] = []
    pos = 0
    for m in CODE_PARTS.finditer(line):
        out.append(pattern.sub(repl, line[pos:m.start()]))
        out.append(m.group(0))
        pos = m.end()
    out.append(pattern.sub(repl, line[pos:]))
    return "".join(out)


def _split_top(text: str, sep: str = ",") -> list[str]:
    """Split at `sep` outside parentheses."""
    depth, part = 0, ""
    parts: list[str] = []
    for ch in text:
        depth += (ch == "(") - (ch == ")")
        if ch == sep and depth == 0:
            parts.append(part)
            part = ""
        else:
            part += ch
    parts.append(part)
    return parts


def _locals(prologue: list[str]) -> list[tuple[str, str]] | None:
    """(type, name) of every variable the prologue declares, or None when a
    declaration has a form this pass does not understand."""
    out: list[tuple[str, str]] = []
    for line in prologue:
        code = _code_only(line).strip()
        if not code or code.startswith("#") or code.startswith("extern "):
            continue
        m = DECL.match(code)
        if not m:
            if BODY_DECL.match(code):
                return None
            continue
        for part in _split_top(m.group(2)):
            name = part.split("=")[0].strip()
            if not re.fullmatch(r"[A-Za-z_]\w*", name):
                return None
            out.append((m.group(1), name))
    return out


class Unsplittable(Exception):
    pass


def _group1(pattern: re.Pattern[str], line: str, why: str) -> str:
    """Group 1 of `pattern` matched at the start of `line`; Unsplittable(why)
    when it does not match."""
    m = pattern.match(line)
    if m is None:
        raise Unsplittable(why)
    return m.group(1)


def _parse(code: str) -> tuple[list[str], list[str], list[str], list[str],
                               list[str], str]:
    """(header, prologue, body, epilogue, tail, name) of one generated
    function; tail starts at its closing brace."""
    lines = code.split("\n")
    head = next((i for i, l in enumerate(lines) if HEAD.match(l)), None)
    if head is None or head + 1 >= len(lines) or lines[head + 1] != "{":
        raise Unsplittable("no function head")
    name = _group1(HEAD, lines[head], "no function head")
    close = max(i for i, l in enumerate(lines) if l == "}")
    inner = lines[head + 2:close]
    first = next((i for i, l in enumerate(inner) if LABEL.match(l)), None)
    if first is None:
        raise Unsplittable("no label")
    prologue, body = inner[:first], inner[first:]
    end = len(body)
    while end > 0 and (not body[end - 1].strip()
                       or body[end - 1].strip().startswith("#undef")):
        end -= 1
    epilogue = body[end:]
    return lines[:head], prologue, body[:end], epilogue, lines[close:], name


def _cut_points(body: list[str]) -> dict[int, bool]:
    """Body line indices before which a cut is allowed, each marked True when
    the line is a label: function level, after a complete statement."""
    cuts: dict[int, bool] = {}
    depth, prev_done = 0, False
    for i, line in enumerate(body):
        code = _code_only(line).strip()
        if code.startswith("#"):
            raise Unsplittable("preprocessor line in body")
        if depth == 0 and BODY_DECL.match(code):
            raise Unsplittable("declaration in body")
        # An `else` line continues the `if` above it: the lifter writes some
        # if/else statements on two top-level lines.
        if depth == 0 and prev_done and code and not ELSE.match(code):
            cuts[i] = bool(LABEL.match(line))
        depth += code.count("{") - code.count("}")
        if depth < 0:
            raise Unsplittable("unbalanced braces")
        if code:
            prev_done = depth == 0 and (code.endswith(";") or code.endswith("}"))
    if depth != 0:
        raise Unsplittable("unbalanced braces")
    return cuts


def _choose_cuts(body: list[str], cuts: dict[int, bool], labels: dict[str, int],
                 chunk: int) -> list[int]:
    """Cut positions. Each chunk aims at `chunk` lines; within half a chunk
    either way, prefer a cut no loop back edge spans, then the fewest jumps
    crossing it, then a label over a statement boundary, then the target."""
    n = len(body)
    back = [0] * (n + 2)
    fwd = [0] * (n + 2)
    for g, line in enumerate(body):
        for target in GOTO.findall(_code_only(line)):
            t = labels.get(target)
            if t is None:
                continue
            lo, hi = min(g, t), max(g, t)
            arr = back if t <= g else fwd
            arr[lo + 1] += 1          # spans cuts before lines lo+1 .. hi
            arr[hi + 1] -= 1
    for arr in (back, fwd):
        for i in range(1, n + 1):
            arr[i] += arr[i - 1]
    chosen: list[int] = []
    start = 0
    order = sorted(cuts)
    while n - start > chunk * 3 // 2:
        target = start + chunk
        # At least one line on: with one-line chunks, start (a cut itself)
        # would otherwise be chosen again for ever.
        lo = start + max(chunk // 2, 1)
        hi = min(start + chunk * 3 // 2, n - chunk // 2)
        window = [c for c in order if lo <= c <= hi]
        if not window:
            later = [c for c in order if c > start and n - c >= chunk // 2]
            if not later:
                break
            window = later[:1]
        best = min(window, key=lambda c: (
            back[c] * 1000 + fwd[c] * 4 + (0 if cuts[c] else 2)
            + abs(c - target) * 8 // chunk, c))
        chosen.append(best)
        start = best
    return chosen


def split_function(code: str, max_lines: int) -> tuple[str, str]:
    """(code, outcome). outcome is 'small', 'split:<chunks>' or
    'whole:<reason>'. Splits a function longer than max_lines into chunks of
    about max_lines / 2."""
    if max_lines <= 0 or code.count("\n") <= max_lines:
        return code, "small"
    try:
        return _split(code, max_lines)
    except Unsplittable as e:
        return code, f"whole:{e}"


def _split(code: str, max_lines: int) -> tuple[str, str]:
    header, prologue, body, epilogue, tail, name = _parse(code)
    if "setjmp" in "\n".join(prologue + body):
        raise Unsplittable("setjmp")
    vars_ = _locals(prologue)
    if vars_ is None:
        raise Unsplittable("prologue declaration")
    names = [v for _, v in vars_]
    for line in body:
        text = _code_only(line)
        for v in names:
            # Only a call argument (RC_ROT's &_cf): the pointer dies with
            # the statement. Anything else could outlive a chunk.
            for amp in re.finditer(rf"&\s*{re.escape(v)}\b", text):
                before = text[:amp.start()].rstrip()
                prev = before[-1:]
                if prev == "&" or text[amp.start() + 1:amp.start() + 2] == "&":
                    continue                      # &&
                if prev.isalnum() or prev in "_]":
                    continue                      # binary and
                # After ')' it may be a cast, (uintptr_t)&_cf: not safe.
                if prev not in "(,":
                    raise Unsplittable(f"address of {v}")

    # Entry variants (entry_stub) start with a jump to their entry label.
    entry_label: str | None = None
    while prologue and not prologue[-1].strip():
        prologue = prologue[:-1]
    if prologue:
        m = re.fullmatch(r"\s*goto\s+([A-Za-z_]\w*)\s*;\s*", prologue[-1])
        if m:
            entry_label = m.group(1)
            prologue = prologue[:-1]

    cuts = _cut_points(body)
    labels: dict[str, int] = {}
    for i, line in enumerate(body):
        m = LABEL.match(line)
        if m:
            labels[m.group(1)] = i
    chunk = max(max_lines // 2, 1)
    chosen = _choose_cuts(body, cuts, labels, chunk)
    if not chosen:
        raise Unsplittable("no cut point")

    # A cut that is not at a label gets one.
    body = list(body)
    placed: list[int] = []
    shift = 0
    for k, c in enumerate(chosen):
        at_label = cuts[c]
        c += shift
        if not at_label:
            lab = f"{name}_split{k + 1}"
            body.insert(c, f"{lab}: ;")
            for x in labels:
                if labels[x] >= c:
                    labels[x] += 1
            labels[lab] = c
            shift += 1
        placed.append(c)
    chosen = placed
    bounds = [0] + chosen + [len(body)]
    chunks = [body[bounds[k]:bounds[k + 1]] for k in range(len(bounds) - 1)]
    chunk_of = {lab: next(k for k in range(len(chunks)) if bounds[k] <= i < bounds[k + 1])
                for lab, i in labels.items()}

    entries: list[set[str]] = [set() for _ in chunks]
    for k, ch in enumerate(chunks):
        entries[k].add(_group1(LABEL, ch[0], "chunk without a label"))
    if entry_label is not None:
        if entry_label not in chunk_of:
            raise Unsplittable("entry label missing")
        entries[chunk_of[entry_label]].add(entry_label)
    cross = 0
    for k, ch in enumerate(chunks):
        for line in ch:
            for t in GOTO.findall(_code_only(line)):
                if t in chunk_of and chunk_of[t] != k:
                    entries[chunk_of[t]].add(t)
                    cross += 1
    ids: dict[str, int] = {}
    for k, labs in enumerate(entries):
        if len(labs) >= 1 << CHUNK_SHIFT:
            raise Unsplittable("too many entries")
        for j, lab in enumerate(sorted(labs, key=lambda x: labels[x])):
            ids[lab] = ((k + 1) << CHUNK_SHIFT) | j

    def eid(lab: str) -> str:
        return f"0x{ids[lab]:X}u"

    st = f"{name}_st"
    store = "".join(f"_s->{v} = {v}; " for v in names)
    defines: list[str] = []
    keep: list[str] = []
    cont = False
    for line in prologue:
        if cont or line.lstrip().startswith("#"):
            defines.append(line)
            cont = line.rstrip().endswith("\\")
        else:
            keep.append(line)
    undefs = [l for l in epilogue if l.strip().startswith("#undef")]
    rest = [l for l in epilogue if not l.strip().startswith("#undef")]

    out = list(header)
    note = f" * Split into {len(chunks)} chunks (--split-functions)"
    close = max((i for i, l in enumerate(out) if l.strip() == "*/"), default=None)
    if close is not None:
        out.insert(close, note)
    out.append(f"struct {st} {{ uint32_t next; "
               + "".join(f"{t} {v}; " for t, v in vars_) + "};")
    for k in range(len(chunks)):
        out.append(f"static RECOMP_NOINLINE void {name}_c{k}(struct {st} *_s);")
    out.extend(defines)
    out.append(f"void {name}(void)")
    out.append("{")
    out.extend(keep)
    first = entry_label or _group1(LABEL, chunks[0][0], "chunk without a label")
    out.append(f"    struct {st} _st = {{ {eid(first)}"
               + "".join(f", {v}" for v in names) + " };")
    out.append("    while (_st.next) {")
    out.append(f"        switch (_st.next >> {CHUNK_SHIFT}) {{")
    for k in range(len(chunks)):
        out.append(f"        case {k + 1}u: {name}_c{k}(&_st); break;")
    out.append("        default: return;")
    out.append("        }")
    out.append("    }")
    out.append("}")
    out.append("")

    for k, ch in enumerate(chunks):
        out.append(f"static RECOMP_NOINLINE void {name}_c{k}(struct {st} *_s)")
        out.append("{")
        if vars_:
            out.append("    " + " ".join(f"{t} {v} = _s->{v};" for t, v in vars_))
        out.append("    uint32_t _entry = _s->next;")
        out.append("    _s->next = 0;")
        out.append("    switch (_entry) {")
        for lab in sorted(entries[k], key=lambda x: labels[x]):
            out.append(f"    case {eid(lab)}: goto {lab};")
        out.append("    default: return;")
        out.append("    }")

        def jump(m: re.Match[str], k: int = k) -> str:
            t = m.group(1)
            if t in chunk_of and chunk_of[t] != k:
                return f"{{ {store}_s->next = {eid(t)}; return; }}"
            return m.group(0)
        for line in ch:
            out.append(_sub_code(GOTO, jump, line))
        if k + 1 < len(chunks):
            nxt = _group1(LABEL, chunks[k + 1][0], "chunk without a label")
            out.append(f"    {store}_s->next = {eid(nxt)}; return;")
        out.append("}")
        out.append("")
    out.extend(rest)
    out.extend(undefs)
    # The original closing brace is replaced by the chunks; keep what follows.
    out.extend(tail[1:])
    return "\n".join(out), f"split:{len(chunks)}:{cross}"
