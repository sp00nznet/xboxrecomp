"""tests for tools/env_probe.py, driving a fake game instead of a real exe."""

from __future__ import annotations

import contextlib
import io
import os
import subprocess
import sys

import pytest

from tools import env_probe


@pytest.fixture(autouse=True)
def four_late_switches(monkeypatch):
    """One more LATE switch than the tool has, so that the long pass can meet
    a title that needs two together while two others break it."""
    monkeypatch.setattr(env_probe, "LATE", ["RECOMP_HEAP_RECLAIM=1"] + env_probe.LATE)


FAKE_GAME = r'''
import os, sys
e = os.environ.get
files = 8 if e("RECOMP_PB_EXEC") else 5 if e("RECOMP_AC97_READY") else 3
for i in range(files):
    print("  [FILE] D:\\g\\f%d.bin (disp 1 opts 0x0 from 0x00011000) -> 0x00000000" % i)
print("  [FILE] D:\\g\\gone.bin (disp 1) -> 0xC0000034 FAILED (win32 err=2)")
for i in range(1, 3):
    print("  [KERNEL] PsCreateSystemThreadEx #%d: routine=0x00012345 ctx1=0 ctx2=0" % i)
if e("RECOMP_PB_EXEC") and e("RECOMP_VBLANK"):
    print("[GPU] 30.00 fps (%d flips)" % (121 if e("RECOMP_FLIP_PACING") else 120))
if e("RECOMP_GUEST_LOCK"):
    for i in range(20):
        print("  [FILE] D:\\g\\x%d.bin (disp 1 opts 0x0 from 0x00011000) -> 0x00000000" % i)
    print("[CRASH] Access violation at RIP=0x1, fault addr=0x0 (read)")
    sys.exit(1)
'''


def test_measure_reads_every_signal():
    m = env_probe.measure(
        "  [FILE] a (disp 1 opts 0x0 from 0x1) -> 0x00000000\n"
        "  [FILE] a (disp 1 opts 0x0 from 0x1) -> 0x00000000\n"
        "  [FILE] b (disp 1) -> 0xC0000034 FAILED\n"
        "  [KERNEL] PsCreateSystemThreadEx #4: routine=0x1\n"
        "[GPU] 1.00 fps (7 flips)\n[GPU] 2.00 fps (9 flips)\n", 12.7, False)
    assert m == {"alive": 12, "flips": 9, "files": 1, "threads": 4, "crashed": False,
                 "exit": "", "stalled": False, "late_flips": 2}
    m = env_probe.measure("[EXIT] HalReturnToFirmware routine=2\n", 0.1, False)
    assert m["exit"] == "HalReturnToFirmware routine=2" and m["alive"] == 0
    m = env_probe.measure("  [KERNEL] *** KeBugCheck: code=0x00000000 ***\n", 30, False)
    assert m["crashed"] and m["exit"] == "KeBugCheck: code=0x00000000"


def test_further_respects_order_noise_and_crashes():
    base = {"alive": 30, "flips": 0, "files": 10, "threads": 2, "crashed": False}
    assert env_probe.further(dict(base, files=12), base, {})
    assert not env_probe.further(dict(base, files=12), base, {"files": 3})
    assert not env_probe.further(dict(base, files=11), base, {})     # under 10%
    assert not env_probe.further(dict(base, flips=61), dict(base, flips=60), {})
    assert not env_probe.further(dict(base, alive=10, files=99), base, {})
    assert not env_probe.further(dict(base, files=99, crashed=True), base, {})
    crashed = dict(base, alive=3, crashed=True)
    assert env_probe.further(dict(crashed, alive=8), crashed, {})
    assert env_probe.further(dict(base, files=1), dict(base, crashed=True), {})


def test_files_outrank_flips_unless_drawing_stops():
    # a loading screen flips fast: five times the files at fewer flips is further
    load = {"alive": 30, "flips": 24603, "files": 8, "threads": 2, "crashed": False}
    assert env_probe.further(dict(load, flips=20189, files=45), load, {})
    # but more files with drawing gone is a regression, not progress
    assert not env_probe.further(dict(load, flips=0, files=45), load, {})
    # from nothing drawn, more files still counts
    dark = dict(load, flips=0)
    assert env_probe.further(dict(dark, files=12), dark, {})


def test_cycle_keeps_what_helps_and_locks_it(tmp_path, monkeypatch):
    game = tmp_path / "fake_game.py"
    game.write_text(FAKE_GAME)
    env = tmp_path / "recomp.env"
    env.write_text("# switches\nRECOMP_FB_WINDOW=1\n#RECOMP_PB_EXEC=1\n#RECOMP_VBLANK=1\n")
    monkeypatch.chdir(tmp_path)
    for k in ("RECOMP_PB_EXEC", "RECOMP_VBLANK", "RECOMP_GUEST_LOCK", "RECOMP_MUTE",
              "RECOMP_AC97_READY", "RECOMP_FLIP_PACING"):
        monkeypatch.delenv(k, raising=False)
    code = env_probe.main([
        "--secs", "20", "--env", str(env), "--logs", str(tmp_path / "logs"),
        "--only", "RECOMP_GUEST_LOCK=1,RECOMP_AC97_READY=1,RECOMP_PB_EXEC=1,RECOMP_MUTE=1,"
                  "RECOMP_VBLANK=1,RECOMP_FLIP_PACING=1,RECOMP_FB_WINDOW=0",
        "--lock", sys.executable, str(game)])
    assert code == 0
    text = env.read_text()
    assert "\nRECOMP_PB_EXEC=1\n" in text            # files 5 -> 8
    assert "\nRECOMP_VBLANK=1\n" in text             # flips, on top of PB_EXEC
    assert "RECOMP_GUEST_LOCK" not in text           # more files, but crashed
    assert "RECOMP_MUTE" not in text                 # no gain
    assert "RECOMP_FLIP_PACING" not in text          # one extra flip: noise
    assert "RECOMP_AC97_READY" not in text           # kept, then PB_EXEC covers it
    assert text.count("RECOMP_FB_WINDOW") == 1       # already on: not retried
    assert text.count("# env_probe") == 2
    # 2 plain + 6 tried (FB_WINDOW is on already) + 2 on top of GUEST_LOCK,
    # which crashed after more files + 2 retried in pass 2 (tried before the
    # last KEEP) + 3 checks of the picks
    assert len(list((tmp_path / "logs").glob("*.log"))) == 16   # 15 + the long final run


def test_run_stops_at_the_titles_exit_line(tmp_path):
    game = tmp_path / "reboots.py"
    game.write_text("import sys, time\n"
                    "print('[EXIT] HalReturnToFirmware routine=2', flush=True)\n"
                    "time.sleep(20)\n")
    m = env_probe.run_once([sys.executable, str(game)], {}, 15, str(tmp_path / "r.log"))
    assert m["alive"] < 5 and not m["crashed"]
    assert m["exit"] == "HalReturnToFirmware routine=2"


def test_a_bundle_finds_switches_that_only_help_together(tmp_path, monkeypatch):
    game = tmp_path / "pair.py"
    game.write_text("import os\n"
                    "if os.environ.get('RECOMP_PB_EXEC') and os.environ.get('RECOMP_DISPATCH_GATE'):\n"
                    "    print('[GPU] 30.00 fps (900 flips)')\n")
    env = tmp_path / "recomp.env"
    env.write_text("#RECOMP_PB_EXEC=1\n#RECOMP_DISPATCH_GATE=1\n")
    for k in ("RECOMP_PB_EXEC", "RECOMP_DISPATCH_GATE"):
        monkeypatch.delenv(k, raising=False)
    assert env_probe.main([
        "--secs", "20", "--env", str(env), "--logs", str(tmp_path / "logs"),
        "--only", "RECOMP_PB_EXEC=1,RECOMP_DISPATCH_GATE=1,"
                  "RECOMP_PB_EXEC=1+RECOMP_DISPATCH_GATE=1,bogus",
        "--lock", sys.executable, str(game)]) == 0
    text = env.read_text()
    assert "\nRECOMP_PB_EXEC=1\n" in text and "\nRECOMP_DISPATCH_GATE=1\n" in text
    assert text.count("# env_probe") == 2


BRANCH_GAME = r'''
import os, sys
e = os.environ.get
files = 3
if e("RECOMP_PB_EXEC"):
    files = 6
    if not e("RECOMP_AC97_READY"):
        for i in range(files):
            print("  [FILE] D:\\g\\f%d.bin (disp 1 opts 0x0 from 0x00011000) -> 0x00000000" % i)
        print("[CRASH] Access violation at RIP=0x1, fault addr=0x0 (read)")
        sys.exit(1)
    print("[GPU] 60.00 fps (900 flips)")
for i in range(files):
    print("  [FILE] D:\\g\\f%d.bin (disp 1 opts 0x0 from 0x00011000) -> 0x00000000" % i)
'''


def test_a_crash_further_on_is_tried_with_the_others(tmp_path, monkeypatch):
    game = tmp_path / "branch_game.py"
    game.write_text(BRANCH_GAME)
    env = tmp_path / "recomp.env"
    env.write_text("# switches\n")
    monkeypatch.chdir(tmp_path)
    for k in ("RECOMP_PB_EXEC", "RECOMP_AC97_READY", "RECOMP_MUTE"):
        monkeypatch.delenv(k, raising=False)
    code = env_probe.main([
        "--secs", "20", "--env", str(env), "--logs", str(tmp_path / "logs"),
        "--only", "RECOMP_PB_EXEC=1,RECOMP_MUTE=1,RECOMP_AC97_READY=1",
        "--lock", sys.executable, str(game)])
    assert code == 0
    text = env.read_text()
    # alone, PB_EXEC crashes (after more files) and AC97 does nothing: only the
    # pair gets the title drawing, so both are kept
    assert "\nRECOMP_PB_EXEC=1\n" in text
    assert "\nRECOMP_AC97_READY=1\n" in text
    assert "RECOMP_MUTE" not in text


def test_one_or_two_extra_flips_are_noise():
    base = {"alive": 30, "flips": 0, "files": 8, "threads": 1, "crashed": False, "exit": ""}
    assert not env_probe.further(dict(base, flips=1), base, {})
    assert not env_probe.further(dict(base, flips=2), base, {})
    assert env_probe.further(dict(base, flips=3), base, {})


GATED_GAME = r'''
import os, sys
e = os.environ.get
if not e("RECOMP_ETH_LINK"):
    print("[EXIT] HalReturnToFirmware routine=2")
    sys.exit(0)
for i in range(8 if e("RECOMP_PB_EXEC") else 4):
    print("  [FILE] D:\\g\\f%d.bin (disp 1 opts 0x0 from 0x00011000) -> 0x00000000" % i)
'''


def test_switches_tried_before_a_gate_opens_get_a_second_pass(tmp_path, monkeypatch):
    game = tmp_path / "gated_game.py"
    game.write_text(GATED_GAME)
    env = tmp_path / "recomp.env"
    env.write_text("# switches\n")
    monkeypatch.chdir(tmp_path)
    for k in ("RECOMP_ETH_LINK", "RECOMP_PB_EXEC", "RECOMP_MUTE"):
        monkeypatch.delenv(k, raising=False)
    code = env_probe.main([
        "--secs", "20", "--env", str(env), "--logs", str(tmp_path / "logs"),
        "--only", "RECOMP_PB_EXEC=1,RECOMP_MUTE=1,RECOMP_ETH_LINK=0",
        "--lock", sys.executable, str(game)])
    assert code == 0
    text = env.read_text()
    # the title quits at once until the cable is unplugged; PB_EXEC only
    # shows on the second pass, on top of ETH_LINK
    assert "\nRECOMP_ETH_LINK=0\n" in text
    assert "\nRECOMP_PB_EXEC=1\n" in text
    assert "RECOMP_MUTE" not in text


def test_each_run_keeps_its_last_frame(tmp_path, monkeypatch):
    monkeypatch.delenv("RECOMP_FB_DUMP", raising=False)
    game = tmp_path / "draws.py"
    game.write_text("import os\n"
                    "p = os.environ['RECOMP_FB_DUMP']\n"
                    "for i in range(3):\n"
                    "    open('%s%05d.bmp' % (p, i), 'wb').write(b'BM%d' % i)\n")
    m = env_probe.run_once([sys.executable, str(game)], {}, 15, str(tmp_path / "01_x.log"))
    assert m["shot"].endswith("01_x_frame00002.bmp")
    assert [p.name for p in tmp_path.glob("*.bmp")] == ["01_x_frame00002.bmp"]
    nodraw = tmp_path / "quiet.py"
    nodraw.write_text("pass\n")
    assert env_probe.run_once([sys.executable, str(nodraw)], {}, 15,
                              str(tmp_path / "02_y.log"))["shot"] is None


def test_lit_reads_a_bmp_and_ranks_after_files(tmp_path):
    import struct
    w, h = 16, 16
    row = (w * 3 + 3) & ~3
    px = bytearray(row * h)
    for y in range(h // 2):                  # top half white
        for x in range(w):
            px[y * row + x * 3: y * row + x * 3 + 3] = b"\xff\xff\xff"
    hdr = b"BM" + struct.pack("<IHHI", 54 + len(px), 0, 0, 54)
    dib = struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(px), 0, 0, 0, 0)
    f = tmp_path / "f.bmp"
    f.write_bytes(hdr + dib + bytes(px))
    assert env_probe.bmp_lit(str(f), step=1) == 50
    assert env_probe.bmp_lit(str(tmp_path / "none.bmp")) == 0
    base = {"alive": 30, "flips": 3000, "files": 129, "threads": 4, "crashed": False, "lit": 0}
    assert env_probe.further(dict(base, lit=60), base, {})          # title drawn
    assert not env_probe.further(dict(base, lit=3), base, {})       # under the floor
    assert env_probe.further(dict(base, files=150, lit=0), dict(base, lit=60), {})


def test_switches_the_exe_does_not_read_are_skipped(tmp_path):
    exe = tmp_path / "game.exe"
    exe.write_bytes(b"MZ\0RECOMP_PB_EXEC\0RECOMP_VBLANK\0")
    tries = ["RECOMP_PB_EXEC=1", "RECOMP_USB=1",
             "RECOMP_PB_EXEC=1+RECOMP_VBLANK=1", "RECOMP_PB_EXEC=1+RECOMP_HEAP_RECLAIM=1"]
    assert env_probe.not_in_exe(str(exe), tries) == [
        "RECOMP_USB=1", "RECOMP_PB_EXEC=1+RECOMP_HEAP_RECLAIM=1"]
    # a launcher or script with no switch names at all is not judged
    launcher = tmp_path / "run.py"
    launcher.write_text("print('hi')\n")
    assert env_probe.not_in_exe(str(launcher), tries) == []
    assert env_probe.not_in_exe(str(tmp_path / "missing.exe"), tries) == []


def test_frames_that_stop_are_a_freeze():
    def stalled(*flips):
        return env_probe.measure("".join("[GPU] 1.00 fps (%d flips)\n" % n for n in flips),
                                 150, False)["stalled"]
    assert stalled(600, 1200, 1200)          # none between the last two reports
    assert not stalled(600, 1200)            # still drawing at the end
    assert not stalled(1200)                 # one report says nothing yet
    assert not stalled(2, 2)                 # one or two frames are not drawing
    assert not stalled()
    froze = {"alive": 150, "flips": 5700, "files": 10, "threads": 2, "crashed": False,
             "lit": 90, "stalled": True, "late_flips": 0}
    going = dict(froze, stalled=False, late_flips=1800)
    assert env_probe.unfroze(dict(going, flips=9000), froze, {})
    # fewer frames in all than the run that froze, which flipped fast before
    # it stopped: still drawing at the end is what counts
    assert env_probe.unfroze(dict(going, flips=29929, files=49, lit=92),
                             dict(froze, flips=36074, files=40, lit=90), {})
    assert env_probe.unfroze(dict(going, flips=29929), dict(froze, flips=36074), {})
    # a run that never drew, stopped drawing, crashed or did clearly worse
    # did not get past it
    assert not env_probe.unfroze(dict(going, flips=0, late_flips=0), froze, {})
    assert not env_probe.unfroze(dict(going, flips=0, late_flips=0, files=40), froze, {})
    assert not env_probe.unfroze(dict(going, late_flips=2), froze, {})
    assert not env_probe.unfroze(dict(going, crashed=True), froze, {})
    assert not env_probe.unfroze(dict(going, files=5), froze, {})
    assert not env_probe.unfroze(dict(going, stalled=True), froze, {})
    assert not env_probe.unfroze(going, dict(froze, stalled=False), {})
    # a black last frame is not past anything, however fast it flips
    assert not env_probe.unfroze(dict(going, lit=1, flips=357724), froze, {})
    assert env_probe.unfroze(dict(going, lit=6), froze, {})
    # the run that froze can end on its own early: living longer does not
    # outrank opening clearly fewer files (seen: 330 s and 14 files, black,
    # against a frozen run of 103 s and 49 files)
    real_froze = dict(froze, alive=103, files=49, threads=3, lit=99, flips=28004)
    assert not env_probe.unfroze(dict(going, alive=330, files=14, threads=2, lit=1,
                                      flips=357724), real_froze, {})
    assert not env_probe.unfroze(dict(going, alive=330, files=14, threads=3, lit=90),
                                 real_froze, {})
    assert not env_probe.unfroze(dict(going, alive=330, files=49, threads=2, lit=90),
                                 real_froze, {})
    assert env_probe.unfroze(dict(going, alive=330, files=49, threads=3, lit=98,
                                  flips=46052), real_froze, {})
    # a darker picture alone is not worse: a later screen can be darker
    assert env_probe.unfroze(dict(going, alive=330, files=49, threads=3, lit=40),
                             real_froze, {})


def test_late_flips_count_the_last_three_reports():
    def late(*flips):
        return env_probe.measure("".join("[GPU] 1.00 fps (%d flips)\n" % n for n in flips),
                                 150, False)["late_flips"]
    assert late(100, 200, 300, 400, 500) == 300
    assert late(100, 200) == 100
    assert late(500, 500, 500, 500) == 0
    assert late() == 0


def test_late_stall_switches_are_candidates():
    for c in ("RECOMP_VBLANK=paced", "RECOMP_GUEST_CPUS=one",
              "RECOMP_GUEST_LOCK=1+RECOMP_GUEST_CPUS=one"):
        assert c in env_probe.CANDIDATES
    # the late pass only retries what the probe may try at all: a switch on
    # in recomp.env, or one the exe does not read, is skipped there too
    assert set(env_probe.LATE) <= set(env_probe.CANDIDATES)


LATE_ONLY = ("RECOMP_PB_EXEC=1,RECOMP_HEAP_RECLAIM=1,RECOMP_GUEST_LOCK=1,"
             "RECOMP_GUEST_CPUS=one,RECOMP_VBLANK=paced")


def late_title(runs, needs, crash_with=(), more_files=(), freeze_at=95, fast=1,
               black_with=(), froze_exits=False):
    """A stand-in for run_once: a title that draws 60 frames a second once
    RECOMP_PB_EXEC is on, with a [GPU] report every 10 s, and whose frames
    stop `freeze_at` s in unless every KEY=VALUE in `needs` is on. Past that
    point each KEY=VALUE of `more_files` that is on opens 10 more files.
    Every KEY=VALUE in `crash_with` on at once crashes it. `fast` times the
    frames come while it is heading for the freeze (a loading screen that
    flips fast before it stops). Its last frame is lit when it draws, black
    when every KEY=VALUE in `black_with` is on: then it flips 20 times as
    fast, never freezes and opens as many files as one that freezes (a broken
    load on a black screen). With `froze_exits`, a run that freezes ends on
    its own 8 s later, so it lives less long than one that does not."""
    def run_once(cmd, extra, secs, log_path, cwd=None):
        runs.append(os.path.basename(log_path))
        crashed = bool(crash_with) and all(extra.get(k) == v for k, v in crash_with)
        black = bool(black_with) and all(extra.get(k) == v for k, v in black_with)
        text = ""
        if extra.get("RECOMP_PB_EXEC"):
            fixed = black or all(extra.get(k) == v for k, v in needs)
            end = secs if fixed else min(secs, freeze_at)
            rate = 1200 if black else 60 if fixed else 60 * fast
            text = "".join("[GPU] 60.00 fps (%d flips)\n" % (rate * min(t, end))
                           for t in range(10, int(secs) + 1, 10))
            files = 10
            if fixed and not black and secs > freeze_at:
                files += 10 + 10 * sum(extra.get(k) == v for k, v in more_files)
            text += "".join("  [FILE] D:\\g\\f%d.bin (disp 1 opts 0x0 from 0x1) -> 0x00000000\n"
                            % i for i in range(files))
        alive = secs
        if froze_exits and extra.get("RECOMP_PB_EXEC") and not fixed and secs > freeze_at:
            alive = freeze_at + 8
        m = env_probe.measure(text, alive, crashed)
        m.update(shot=None, lit=90 if extra.get("RECOMP_PB_EXEC") and not black else 0,
                 log=os.path.basename(log_path))
        return m
    return run_once


def _probe(tmp_path, monkeypatch, fake, *more):
    env = tmp_path / "recomp.env"
    env.write_text("# switches\n")
    for k in ("RECOMP_PAD_SCRIPT", "RECOMP_PAD_LIVE"):
        monkeypatch.delenv(k, raising=False)
    monkeypatch.setattr(env_probe, "run_once", fake)
    assert env_probe.main(["--secs", "30", "--env", str(env), "--logs", str(tmp_path / "logs"),
                           "--only", LATE_ONLY, "--lock", *more, "game.exe"]) == 0
    return env.read_text()


def test_a_late_stall_is_tried_in_long_runs(tmp_path, monkeypatch):
    runs = []
    text = _probe(tmp_path, monkeypatch, late_title(
        runs, [("RECOMP_HEAP_RECLAIM", "1"), ("RECOMP_GUEST_LOCK", "1")],
        more_files=[("RECOMP_VBLANK", "paced")]))
    # 30 s runs end before the freeze: only PB_EXEC shows there. The final
    # run (150 s) froze, all four together got past it, and leaving each out
    # once keeps the two the title needs together, plus the one it gets
    # clearly further with once past.
    assert "\nRECOMP_PB_EXEC=1\n" in text
    assert "\nRECOMP_HEAP_RECLAIM=1\n" in text
    assert "\nRECOMP_GUEST_LOCK=1\n" in text
    assert "\nRECOMP_VBLANK=paced\n" in text
    assert "RECOMP_GUEST_CPUS" not in text
    assert text.count("# env_probe") == 4
    assert [r for r in runs if r.startswith(("final", "late"))] == [
        "final.log", "late_together.log",
        "late_without_RECOMP_HEAP_RECLAIM_1.log",
        "late_without_RECOMP_GUEST_LOCK_1.log",
        "late_without_RECOMP_GUEST_CPUS_one.log",
        "late_without_RECOMP_VBLANK_paced.log"]


def test_a_broken_all_together_run_tries_all_but_one(tmp_path, monkeypatch):
    runs = []
    text = _probe(tmp_path, monkeypatch, late_title(
        runs, [("RECOMP_HEAP_RECLAIM", "1"), ("RECOMP_GUEST_LOCK", "1")],
        crash_with=[("RECOMP_GUEST_CPUS", "one"), ("RECOMP_VBLANK", "paced")]))
    # all together crash; the title needs two of them together, so one at a
    # time never gets past. All but one: leaving out a crasher works, and
    # the rest are pruned from there.
    assert "\nRECOMP_HEAP_RECLAIM=1\n" in text
    assert "\nRECOMP_GUEST_LOCK=1\n" in text
    assert "RECOMP_GUEST_CPUS" not in text and "RECOMP_VBLANK" not in text
    assert [r for r in runs if r.startswith("late")] == [
        "late_together.log",
        "late_all_but_RECOMP_HEAP_RECLAIM_1.log",
        "late_all_but_RECOMP_GUEST_LOCK_1.log",
        "late_all_but_RECOMP_GUEST_CPUS_one.log",
        "late_without_RECOMP_HEAP_RECLAIM_1.log",
        "late_without_RECOMP_GUEST_LOCK_1.log",
        "late_without_RECOMP_VBLANK_paced.log"]


def test_a_black_screen_that_flips_on_is_not_past_the_stall(tmp_path, monkeypatch):
    runs = []
    text = _probe(tmp_path, monkeypatch, late_title(
        runs, [("RECOMP_HEAP_RECLAIM", "1")], black_with=[("RECOMP_GUEST_LOCK", "1")],
        froze_exits=True))
    # The frozen final run ends on its own at 103 s. All together (with the
    # switch that breaks the load) flip a black screen to the end of the run,
    # with as many files: that is not past the stall, however long it lived
    # and however fast it flipped. All but that one is, and the pruning keeps
    # only the one it needs.
    assert "\nRECOMP_HEAP_RECLAIM=1\n" in text
    for gone in ("RECOMP_GUEST_LOCK", "RECOMP_GUEST_CPUS", "RECOMP_VBLANK"):
        assert gone not in text
    assert [r for r in runs if r.startswith("late")] == [
        "late_together.log",
        "late_all_but_RECOMP_HEAP_RECLAIM_1.log",
        "late_all_but_RECOMP_GUEST_LOCK_1.log",
        "late_without_RECOMP_HEAP_RECLAIM_1.log",
        "late_without_RECOMP_GUEST_CPUS_one.log",
        "late_without_RECOMP_VBLANK_paced.log"]


def input_title(runs, race_needs, press_at=130):
    """A stand-in for run_once: a title that draws once RECOMP_PB_EXEC is on
    and never freezes, sitting at its title screen (12 files) until the test
    input's first press `press_at` s in. The press reaches it only with
    RECOMP_USB=1; then it loads a race (40 files), which crashes unless every
    KEY=VALUE of `race_needs` is on."""
    def run_once(cmd, extra, secs, log_path, cwd=None):
        runs.append(os.path.basename(log_path))
        text, crashed = "", False
        if extra.get("RECOMP_PB_EXEC"):
            text = "".join("[GPU] 60.00 fps (%d flips)\n" % (60 * t)
                           for t in range(10, int(secs) + 1, 10))
            files = 12
            if secs > press_at and extra.get("RECOMP_USB") == "1":
                files = 40
                crashed = not all(extra.get(k) == v for k, v in race_needs)
            text += "".join("  [FILE] D:\\g\\f%d.bin (disp 1 opts 0x0 from 0x1) -> 0x00000000\n"
                            % i for i in range(files))
        m = env_probe.measure(text, secs, crashed)
        m.update(shot=None, lit=90 if extra.get("RECOMP_PB_EXEC") else 0,
                 log=os.path.basename(log_path))
        return m
    return run_once


def test_late_test_input_finds_the_switches_that_need_it(tmp_path, monkeypatch, capsys):
    runs = []
    fake = input_title(runs, [("RECOMP_GUEST_LOCK", "1"), ("RECOMP_GUEST_CPUS", "one")])
    env = tmp_path / "recomp.env"
    env.write_text("# switches\n")
    monkeypatch.setenv("RECOMP_PAD_SCRIPT", "130000:start,134000:a")
    monkeypatch.delenv("RECOMP_PAD_LIVE", raising=False)
    monkeypatch.setattr(env_probe, "run_once", fake)
    assert env_probe.main(["--secs", "30", "--env", str(env), "--logs", str(tmp_path / "logs"),
                           "--only", LATE_ONLY + ",RECOMP_USB=1", "--lock", "game.exe"]) == 0
    out = capsys.readouterr().out
    text = env.read_text()
    # 30 s runs end long before the first press: USB shows nothing there,
    # and the final run does not freeze. The long pass runs anyway, finds
    # that the press reaches the title with USB and that its race needs the
    # lock pair, and drops the rest.
    assert "RECOMP_PAD_SCRIPT: the first press comes at 130s or later" in out
    assert "No new switch got the game further" not in out
    for on in ("RECOMP_PB_EXEC=1", "RECOMP_USB=1", "RECOMP_GUEST_LOCK=1",
               "RECOMP_GUEST_CPUS=one"):
        assert "\n%s\n" % on in text
    for gone in ("RECOMP_HEAP_RECLAIM", "RECOMP_VBLANK"):
        assert gone not in text
    assert "further with late test input" in text
    assert "The kept set's own run: late_without_RECOMP_VBLANK_paced.log" in out
    late = [r for r in runs if r.startswith("late")]
    assert late[0] == "late_together.log" and len(late) == 6
    # without the test input the same title gets no long pass
    runs.clear()
    monkeypatch.delenv("RECOMP_PAD_SCRIPT")
    env.write_text("# switches\n")
    assert env_probe.main(["--secs", "30", "--env", str(env), "--logs", str(tmp_path / "logs"),
                           "--only", LATE_ONLY + ",RECOMP_USB=1", "--lock", "game.exe"]) == 0
    assert not [r for r in runs if r.startswith("late")]
    assert "RECOMP_USB" not in env.read_text()


def test_late_input_reads_when_the_first_press_comes(tmp_path):
    li = env_probe.late_input
    assert li({}, 30) is None
    assert li({"RECOMP_PAD_SCRIPT": "40000:start,44000:a,46000:down,47000:a:400"}, 30) == \
        ("RECOMP_PAD_SCRIPT", 40.0)
    # out of order, with holds: the earliest time counts
    assert li({"RECOMP_PAD_SCRIPT": "90000:a:400, 20000:start+a"}, 30) == ("RECOMP_PAD_SCRIPT", 20.0)
    # in the first half of a run: the short runs see it
    assert li({"RECOMP_PAD_SCRIPT": "10000:start"}, 30) is None
    script = tmp_path / "menu.txt"
    script.write_text("130000:start\n134000:a\n")
    assert li({"RECOMP_PAD_SCRIPT": "@" + str(script)}, 30) == ("RECOMP_PAD_SCRIPT", 130.0)
    # a script that cannot be read, or live input: any time
    assert li({"RECOMP_PAD_SCRIPT": "@" + str(tmp_path / "missing.txt")}, 30) == \
        ("RECOMP_PAD_SCRIPT", None)
    assert li({"RECOMP_PAD_LIVE": "pad.txt"}, 30) == ("RECOMP_PAD_LIVE", None)
    assert li({"RECOMP_PAD_SCRIPT": "nonsense"}, 30) is None
    assert set(env_probe.INPUT) <= set(env_probe.CANDIDATES)


def test_got_further_wants_clearly_more_files_and_a_picture():
    base = {"alive": 150, "flips": 9000, "files": 12, "threads": 3, "crashed": False,
            "lit": 90, "stalled": False, "late_flips": 1800}
    race = dict(base, files=40)
    gf = env_probe.got_further
    assert gf(race, base, {})
    assert not gf(dict(race, files=13), base, {})          # one more file: noise
    assert not gf(dict(race, crashed=True), base, {})
    assert not gf(dict(race, stalled=True), base, {})
    assert not gf(dict(race, lit=2), base, {})
    assert not gf(dict(race, threads=1), base, {})
    assert gf(dict(race, alive=100), dict(base, alive=150), {})   # living less is not behind


def test_a_late_stall_falls_back_to_one_switch_at_a_time(tmp_path, monkeypatch):
    runs = []
    fake = late_title(runs, [("RECOMP_HEAP_RECLAIM", "1")],
                      crash_with=[("RECOMP_GUEST_LOCK", "1"), ("RECOMP_GUEST_CPUS", "one")])
    monkeypatch.setattr(env_probe, "run_once", fake)
    final = fake(["game.exe"], {"RECOMP_PB_EXEC": "1"}, 150, "final.log")
    assert final["stalled"]
    # two left: all but one is one at a time, so that step is skipped
    two = ["RECOMP_HEAP_RECLAIM=1", "RECOMP_GUEST_LOCK=1+RECOMP_GUEST_CPUS=one"]
    monkeypatch.setattr(env_probe, "LATE", two)
    picks, m = env_probe.late_pass(["game.exe"], ["RECOMP_PB_EXEC=1"], final, {}, two,
                                   150, str(tmp_path))
    assert picks == ["RECOMP_HEAP_RECLAIM=1"] and not m["stalled"]
    assert runs[1:] == ["late_together.log", "late_RECOMP_HEAP_RECLAIM_1.log"]


def test_a_late_stall_that_flipped_fast_before_it_froze(tmp_path, monkeypatch):
    runs = []
    text = _probe(tmp_path, monkeypatch, late_title(
        runs, [("RECOMP_HEAP_RECLAIM", "1")], fast=7))
    # the frozen run flipped 7 times as fast before it stopped, so it has
    # more frames in all than one that draws on to the end: the switch
    # it needs is still what got it past
    assert "\nRECOMP_HEAP_RECLAIM=1\n" in text
    assert text.count("# env_probe") == 2


def test_the_late_pass_runs_when_nothing_new_was_kept(tmp_path, monkeypatch, capsys):
    # a later run: PB_EXEC is on in recomp.env already, so the
    # short runs keep nothing new, and the late pass still gets its turn
    runs = []
    title = late_title(runs, [("RECOMP_HEAP_RECLAIM", "1")])

    def fake(cmd, extra, secs, log_path, cwd=None):
        return title(cmd, dict(extra, RECOMP_PB_EXEC="1"), secs, log_path, cwd)

    env = tmp_path / "recomp.env"
    env.write_text("RECOMP_PB_EXEC=1\n")
    monkeypatch.setattr(env_probe, "run_once", fake)
    assert env_probe.main(["--secs", "30", "--env", str(env), "--logs", str(tmp_path / "logs"),
                           "--only", LATE_ONLY, "--lock", "game.exe"]) == 0
    out = capsys.readouterr().out
    assert "No new switch got the game further in 30s runs." in out
    assert "Helped past the stall: RECOMP_HEAP_RECLAIM=1\n" in out
    text = env.read_text()
    assert text.startswith("RECOMP_PB_EXEC=1\n") and "\nRECOMP_HEAP_RECLAIM=1\n" in text


def test_no_late_pass_while_the_frames_go_on(tmp_path, monkeypatch):
    runs = []
    text = _probe(tmp_path, monkeypatch, late_title(runs, []))
    assert "\nRECOMP_PB_EXEC=1\n" in text and text.count("# env_probe") == 1
    assert "final.log" in runs and not [r for r in runs if r.startswith("late")]
    # nor with --final-secs 0, which turns the long runs off
    runs.clear()
    text = _probe(tmp_path, monkeypatch, late_title(runs, [("RECOMP_GUEST_LOCK", "1")]),
                  "--final-secs", "0")
    assert "RECOMP_GUEST_LOCK" not in text
    assert not [r for r in runs if r.startswith(("final", "late"))]


def test_a_later_value_of_the_same_switch_replaces_the_earlier_pick():
    kept, gone = env_probe.supersede(["RECOMP_VBLANK=1", "RECOMP_PB_EXEC=1",
                                      "RECOMP_VBLANK=paced"])
    assert kept == ["RECOMP_PB_EXEC=1", "RECOMP_VBLANK=paced"]
    assert gone == ["RECOMP_VBLANK=1"]
    # the same value again (a bundle that includes it) replaces nothing
    kept, gone = env_probe.supersede(["RECOMP_PB_EXEC=1",
                                      "RECOMP_PB_EXEC=1+RECOMP_VBLANK=1"])
    assert kept == ["RECOMP_PB_EXEC=1", "RECOMP_PB_EXEC=1+RECOMP_VBLANK=1"] and not gone
    # a bundle stays while any of its switches still counts
    kept, gone = env_probe.supersede(["RECOMP_PB_EXEC=1+RECOMP_VBLANK=1",
                                      "RECOMP_VBLANK=paced"])
    assert kept == ["RECOMP_PB_EXEC=1+RECOMP_VBLANK=1", "RECOMP_VBLANK=paced"] and not gone


def test_the_probe_keeps_one_value_per_switch(tmp_path, monkeypatch):
    game = tmp_path / "vblank.py"
    game.write_text("import os\n"
                    "flips = {'1': 300, 'paced': 600}.get(os.environ.get('RECOMP_VBLANK'), 100)\n"
                    "print('[GPU] 30.00 fps (%d flips)' % flips)\n")
    env = tmp_path / "recomp.env"
    env.write_text("#RECOMP_VBLANK=1\n")
    monkeypatch.delenv("RECOMP_VBLANK", raising=False)
    monkeypatch.chdir(tmp_path)
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        assert env_probe.main([
            "--secs", "20", "--final-secs", "0", "--env", str(env),
            "--logs", str(tmp_path / "logs"),
            "--only", "RECOMP_VBLANK=1,RECOMP_VBLANK=paced",
            "--lock", sys.executable, str(game)]) == 0
    assert "Helped: RECOMP_VBLANK=paced\n" in out.getvalue()
    # one pick: nothing to leave out, so no check runs
    assert not list((tmp_path / "logs").glob("check_without_*.log"))
    text = env.read_text()
    assert "\nRECOMP_VBLANK=paced\n" in text and text.count("# env_probe") == 1


def test_a_late_pick_replaces_an_earlier_value_of_its_switch(tmp_path, monkeypatch, capsys):
    runs = []
    title = late_title(runs, [("RECOMP_VBLANK", "paced")])

    def fake(cmd, extra, secs, log_path, cwd=None):
        # the plain vblank gets it clearly further in the short runs, but
        # only the paced one gets past the late stall
        m = title(cmd, extra, secs, log_path, cwd)
        if extra.get("RECOMP_VBLANK") in ("1", "paced"):
            m["files"] += 10
        return m

    env = tmp_path / "recomp.env"
    env.write_text("# switches\n")
    monkeypatch.setattr(env_probe, "run_once", fake)
    assert env_probe.main(["--secs", "30", "--env", str(env), "--logs", str(tmp_path / "logs"),
                           "--only", "RECOMP_PB_EXEC=1,RECOMP_VBLANK=1,RECOMP_VBLANK=paced",
                           "--lock", "game.exe"]) == 0
    out = capsys.readouterr().out
    assert "Helped: RECOMP_PB_EXEC=1, RECOMP_VBLANK=1\n" in out
    assert "Helped past the stall: RECOMP_VBLANK=paced (replaces RECOMP_VBLANK=1)\n" in out
    assert "Kept: RECOMP_PB_EXEC=1, RECOMP_VBLANK=paced\n" in out
    text = env.read_text()
    assert "\nRECOMP_VBLANK=paced\n" in text and "RECOMP_VBLANK=1" not in text


def test_the_final_run_comes_also_when_nothing_new_helps(tmp_path, monkeypatch):
    # a later run: the picks are on in recomp.env already, so
    # nothing new is kept, and the long run still shows how far they get
    game = tmp_path / "fake_game.py"
    game.write_text(FAKE_GAME)
    env = tmp_path / "recomp.env"
    env.write_text("RECOMP_PB_EXEC=1\n")
    for k in ("RECOMP_PB_EXEC", "RECOMP_ETH_LINK"):
        monkeypatch.delenv(k, raising=False)
    monkeypatch.chdir(tmp_path)
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        assert env_probe.main([
            "--secs", "1", "--final-secs", "2", "--env", str(env),
            "--logs", str(tmp_path / "logs"), "--only", "RECOMP_ETH_LINK=0",
            "--lock", sys.executable, str(game)]) == 0
    assert "final run, 2s:" in out.getvalue()
    assert (tmp_path / "logs" / "final.log").exists()
    assert out.getvalue().rstrip().endswith("No switch got the game further. recomp.env unchanged.")
    assert env.read_text() == "RECOMP_PB_EXEC=1\n"


def test_a_recomp_env_saved_with_a_bom_is_read(tmp_path):
    # Notepad's "UTF-8 with BOM": the first switch must still count as on
    env = tmp_path / "recomp.env"
    env.write_bytes(b"\xef\xbb\xbfRECOMP_PB_EXEC=1\n# RECOMP_VBLANK=1\n")
    assert env_probe.active_switches(str(env)) == {"RECOMP_PB_EXEC": "1"}


def test_lock_changes_a_switch_that_is_already_on(tmp_path):
    """The runtime takes a switch's first line, so a bundle that sets one of
    the file's switches to another value has to change that line."""
    env = tmp_path / "recomp.env"
    env.write_text("RECOMP_VBLANK=paced\nRECOMP_PB_EXEC=1\n#RECOMP_USB=1\n", encoding="utf-8")
    pick = "RECOMP_PB_EXEC=1+RECOMP_VBLANK=1+RECOMP_USB=1"
    env_probe.lock(str(env), [pick], {pick: "flips +3"})
    lines = [x for x in env.read_text(encoding="utf-8").splitlines() if not x.startswith("#")]
    assert lines == ["RECOMP_VBLANK=1", "RECOMP_PB_EXEC=1", "RECOMP_USB=1"]
    assert env_probe.active_switches(str(env)) == {
        "RECOMP_VBLANK": "1", "RECOMP_PB_EXEC": "1", "RECOMP_USB": "1"}


def test_a_switch_named_twice_has_its_first_value(tmp_path):
    env = tmp_path / "recomp.env"
    env.write_text("RECOMP_VBLANK=paced\nRECOMP_VBLANK=1\n", encoding="utf-8")
    assert env_probe.active_switches(str(env)) == {"RECOMP_VBLANK": "paced"}


def test_runs_as_a_file_from_the_game_folder(tmp_path):
    """The documented command: "tools" is not importable from there."""
    probe = os.path.abspath(env_probe.__file__)
    out = subprocess.run([sys.executable, "-I", probe, "--help"], cwd=tmp_path,
                         capture_output=True, text=True)
    assert out.returncode == 0, out.stderr
