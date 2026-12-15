"""tests for tools/env_table.py (a game's recomp.env from the switch docs)."""

from __future__ import annotations

import re

import pytest

from tools import env_table


def _rendered():
    with open(env_table.DOC, encoding="utf-8") as fh:
        return env_table.render(fh.read())


def test_every_documented_switch_gets_a_line():
    with open(env_table.DOC, encoding="utf-8") as fh:
        doc = fh.read()
    rows = [l for l in doc.splitlines() if l.startswith("| `RECOMP_")]
    first = {re.match(r"\| `(RECOMP_[A-Z0-9_]+)", r).group(1) for r in rows}
    lines = set(re.findall(r"^#?(RECOMP_[A-Z0-9_]+)=", _rendered(), re.M))
    assert first - env_table.NOT_IN_FILE <= lines
    assert not lines & env_table.NOT_IN_FILE
    assert len(lines) >= 120


def test_only_the_window_is_on():
    on = re.findall(r"^(RECOMP_[A-Z0-9_]+)=(.*)$", _rendered(), re.M)
    assert on == [("RECOMP_FB_WINDOW", "1")]


@pytest.mark.parametrize("row, want", [
    ("| `RECOMP_X=N` | off | a | `f.c` |", "#RECOMP_X=N"),
    ("| `RECOMP_X` | off | a | `f.c` |", "#RECOMP_X=1"),
    ("| `RECOMP_X` | on | `0` turns it off. | `f.c` |", "#RECOMP_X=0"),
    ("| `RECOMP_X` | 200 | a | `f.c` |", "#RECOMP_X=200"),
    ("| `RECOMP_X[=all]` | off | a | `f.c` |", "#RECOMP_X=1"),
    ("| `RECOMP_X=8\\|16` | off | a | `f.c` |", "#RECOMP_X=8|16"),
    ("| `RECOMP_X=va[:val][,...]` | off | a | `f.c` |", "#RECOMP_X=va[:val][,...]"),
    ("| `RECOMP_X`, `RECOMP_Y` | model default | a | `f.c` |", "#RECOMP_Y=<value>"),
])
def test_row_forms(row, want):
    assert want + "\n" in env_table.render("## S\n" + row + "\n")


def test_write_never_overwrites(tmp_path):
    path = tmp_path / "recomp.env"
    env_table.write(str(path))
    assert path.read_text(encoding="utf-8").startswith("# recomp.env")
    with pytest.raises(FileExistsError):
        env_table.write(str(path))
