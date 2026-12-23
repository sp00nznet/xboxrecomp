"""tests for tools/build_watch.py: stall detection and slow_chunks.txt."""

from __future__ import annotations

import os
import time

from tools import build_watch


def test_stalled_finds_only_old_empty_chunk_objects(tmp_path):
    rel = tmp_path / "game.dir" / "Release"
    rel.mkdir(parents=True)
    now = time.time()
    for name, size, age in [("recomp_0053.obj", 0, 900), ("recomp_0001.obj", 5, 900),
                            ("recomp_0002.obj", 0, 30), ("main.obj", 0, 900)]:
        p = rel / name
        p.write_bytes(b"x" * size)
        os.utime(p, (now - age, now - age))
    assert build_watch.stalled(str(tmp_path), now - 3600, 600, now) == ["recomp_0053.c"]
    # an empty object from before this build started is not this build's stall
    assert build_watch.stalled(str(tmp_path), now - 60, 600, now) == []


def test_ninja_object_names(tmp_path, monkeypatch):
    """Ninja names the object recomp_0053.c.obj, MSBuild recomp_0053.obj."""
    now = time.time()
    obj = tmp_path / "build" / "recomp_0053.c.obj"
    obj.parent.mkdir()
    obj.write_bytes(b"")
    os.utime(obj, (now - 900, now - 900))
    assert build_watch.stalled(str(tmp_path), now - 3600, 600, now) == ["recomp_0053.c"]

    class Proc:                         # a build that never ends by itself
        returncode = None

        def poll(self):
            return None

    monkeypatch.setattr(build_watch.subprocess, "Popen", lambda *a, **k: Proc())
    monkeypatch.setattr(build_watch.time, "sleep", lambda s: None)
    monkeypatch.setattr(build_watch, "kill_tree", lambda proc: None)
    monkeypatch.setattr(build_watch, "stalled", lambda *a: ["recomp_0053.c"])
    assert build_watch.build_once(str(tmp_path), "build", "Release", 600, None) == \
        (None, ["recomp_0053.c"])
    assert not obj.exists()             # the empty object would count as built


def test_add_slow_appends_once(tmp_path):
    p = str(tmp_path / "slow_chunks.txt")
    assert build_watch.add_slow(p, ["recomp_0053.c"]) == ["recomp_0053.c"]
    assert build_watch.add_slow(p, ["recomp_0053.c"]) == []
    text = open(p).read()
    assert text.startswith("#") and text.count("recomp_0053.c") == 1
    assert "\nrecomp_0053.c\n" in text     # a line of its own: CMake reads lines whole


def test_kb_field_reads_tasklist_csv():
    from tools.build_watch import kb_field
    assert kb_field('"cl.exe","31220","Console","1","8,620,412 K"') == 8620412
    assert kb_field('INFO: No tasks are running which match the specified criteria.') == 0


def test_a_listed_chunk_gets_one_more_build_after_configure(tmp_path, monkeypatch, capsys):
    import subprocess
    from tools import build_watch
    (tmp_path / "slow_chunks.txt").write_text("recomp_0006.c\n")   # listed by hand
    monkeypatch.setattr(subprocess, "run", lambda *a, **k: None)
    runs = iter([(None, ["recomp_0006.c"]), (0, [])])
    monkeypatch.setattr(build_watch, "build_once", lambda *a, **k: next(runs))
    assert build_watch.main([str(tmp_path)]) == 0
    runs = iter([(None, ["recomp_0006.c"])] * 2)
    assert build_watch.main([str(tmp_path)]) == 1
    assert "still stalls" in capsys.readouterr().out
