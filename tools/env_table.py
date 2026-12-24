"""Write a game's recomp.env: every RECOMP_* switch, ready to turn on.

The exe reads recomp.env (beside it, else the game folder's copy) at start and applies each KEY=VALUE
line, so a game repo commits the switches its title needs once instead of
every player setting them in the shell (src/kernel/recomp_env.c).

The list comes from docs/runtime/environment-variables.md, the one place
every switch is documented, so it never drifts from the docs. Every switch
is written commented out (off) except RECOMP_FB_WINDOW, so a double-clicked
exe shows a window. Remove a # to turn a switch on for this game only.

    py -3 -m tools.env_table ../mygame/recomp.env
    py -3 -m tools.env_table -            # print it

Never overwrites a file.
"""

from __future__ import annotations

import os
import re
import sys
import textwrap

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOC = os.path.join(REPO_ROOT, "docs", "runtime", "environment-variables.md")

# On in a new game's file: the same for every title, and without it a
# double-clicked exe opens no window at all (wiki: Common Issues, first run).
ON_BY_DEFAULT = {"RECOMP_FB_WINDOW": "1"}
# Read before the file is, so it means nothing inside one.
NOT_IN_FILE = {"RECOMP_ENV_FILE"}

HEADER = """\
# recomp.env: runtime switches for this game.
#
# The exe applies these at start: a recomp.env beside the exe, else this one.
# One KEY=VALUE per line. Remove the # in front of a switch to turn it on.
# A switch set in your shell wins over this file for that run.
# <...>, N and a|b are placeholders: put a real value there.
#
# Keep only what THIS game needs. Every switch is off for other games.
# Full details: xboxrecomp/docs/runtime/environment-variables.md
"""

_CELL_SPLIT = re.compile(r"(?<!\\)\|")
_CODE = re.compile(r"`([^`]*)`")
_LINK = re.compile(r"\[([^\]]*)\]\([^)]*\)")
_VAR = re.compile(r"^(RECOMP_[A-Z0-9_]+)(.*)$")


def _plain(text):
    text = _LINK.sub(r"\1", text.replace("\\|", "|"))
    return text.replace("`", "").replace("**", "").strip()


def parse_doc(text):
    """Yield (section, [(name, example)], default, what) per table row."""
    section = ""
    for line in text.splitlines():
        if line.startswith("## "):
            section = line[3:].strip()
            continue
        if not line.startswith("| `RECOMP_"):
            continue
        cells = [c.strip() for c in _CELL_SPLIT.split(line.strip().strip("|"))]
        if len(cells) < 3:
            continue
        names = []
        for code in _CODE.findall(cells[0]):
            m = _VAR.match(code.replace("\\|", "|"))
            if m:
                rest = m.group(2)   # "=N", "=<va>", "[=all]" (optional), ""
                names.append((m.group(1), rest[1:] if rest.startswith("=") else None))
        if names:
            yield section, names, _plain(cells[1]), _plain(cells[2])


def example_value(example, default):
    if example:
        return example
    if default.isdigit():
        return default
    if default.lower() == "on":
        return "0"
    return "1" if default.lower() in ("off", "list") else "<value>"


def render(doc_text):
    out = [HEADER]
    seen = set()
    last_section = None
    for section, names, default, what in parse_doc(doc_text):
        # A switch with two documented values (RECOMP_CS_MODE) gets a line each.
        names = [n for n in names if n[0] not in NOT_IN_FILE and n not in seen]
        if not names:
            continue
        if section != last_section:
            out.append("\n# ---- %s ----\n" % section)
            last_section = section
        out.extend("# %s\n" % w for w in textwrap.wrap(
            "%s (default: %s)" % (what, default), 74))
        for name, example in names:
            seen.add((name, example))
            if name in ON_BY_DEFAULT:
                out.append("%s=%s\n" % (name, ON_BY_DEFAULT[name]))
            else:
                out.append("#%s=%s\n" % (name, example_value(example, default)))
    return "".join(out)


def write(path, doc=DOC):
    if os.path.exists(path):
        raise FileExistsError("%s exists; env_table never overwrites a file" % path)
    with open(doc, encoding="utf-8") as fh:
        text = render(fh.read())
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    return path


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 1 or argv[0] in ("-h", "--help"):
        print(__doc__.strip())
        return 0 if argv and argv[0] in ("-h", "--help") else 2
    if argv[0] == "-":
        with open(DOC, encoding="utf-8") as fh:
            sys.stdout.write(render(fh.read()))
        return 0
    try:
        print("wrote %s" % write(argv[0]))
    except (OSError, FileExistsError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
