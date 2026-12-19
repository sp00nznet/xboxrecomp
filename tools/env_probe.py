"""Cycle runtime switches and lock in the ones that get a game further.

Runs the game once as it is (twice, to see how much a run varies), then once
more per candidate switch, each for a fixed time. A switch is kept when the
run gets further than the best so far; later candidates are tried on top of
the kept ones, so a switch that only helps after another one still shows.
At the end each kept switch is tried once more without it; one the game does
just as well without is dropped. With --lock the rest go into recomp.env.

"Further" is read from what every title's log has, in this order:
  0. a run that does not crash (or bug check) beats one that does
  1. alive    seconds before it crashed or exited (capped at --secs)
  2. files    distinct game files opened ([FILE] ... -> 0x00000000)
  3. lit      percent of the run's last frame that is not black
  4. flips    frames presented ([GPU] ... flips, with RECOMP_PB_EXEC)
  5. threads  guest threads started (PsCreateSystemThreadEx #N)
A gain counts only when it is bigger than the two plain runs differ by,
bigger than 10% of the best so far, for flips more than 2 (one or two
extra flips are luck, not a fix) and for lit more than 5 points.

A title that quits before a gate (a media check, say) shows nothing for the
switches tried before the one that opens it, so those get a second pass on
top of what was kept (--passes, default 2).

A candidate that crashes after getting further than the best (more files,
threads or flips before the crash) is not a dead end: it moved the title on
to the next thing it needs. Once the pass is done, the other candidates are
tried on top of it (--branches, default 1), and a pair that runs without
crashing and beats the best is kept. Turning on D3D's GPU wait, for one,
can carry a title into its audio start-up, which crashes until the APU
switch is on too.

Run it from the folder you run the game from (the one holding game/):

    py -3 -m tools.env_probe build/Release/my_game.exe
    py -3 -m tools.env_probe build/Release/my_game.exe --secs 60 --lock
    py -3 -m tools.env_probe my_game.exe --only RECOMP_PB_EXEC=1,RECOMP_VBLANK=1

Every run's log is kept in env_probe/ for a closer look, with its last
frame (RECOMP_FB_DUMP, when RECOMP_PB_EXEC draws). best_frame.bmp comes
from one last run with every pick, --final-secs long (150), since many titles
show their menu only after an intro and a frame count cannot tell a title
screen from a splash.

Some stalls come only after a title has drawn for a while: its frames stop
at a movie or a menu that a --secs run never reaches, so the switch that
clears the stall shows no gain above. When the final run's frames stop (its
last two [GPU] reports show the same flip count), the switches made for such
a stall (LATE) are tried on top of the picks in runs as long as the final
one: all together first, then each left out once, so a pair that only helps
together is found and one that does nothing is dropped; when all together do
not help, each left out of the whole set once (one of them may be what breaks
the rest), then one at a time. A switch is kept there when frames still come
over the run's last 30 s (not more frames in all: a title can flip fast before
it freezes), its last frame is not black, it does not crash, and it opened no
clearly fewer files and started no clearly fewer threads (how long the frozen
run lived is not compared: one that froze can end on its own early). The final
run and this pass come also when no new switch was kept, as on a later
run with the earlier picks already on in recomp.env.

Test input (RECOMP_PAD_SCRIPT, RECOMP_PAD_LIVE) is inherited by every run. A
press that comes late in a --secs run, or after it, never shows there, nor does
a switch that only matters once the title has input: its pad is a USB device,
so without RECOMP_USB a scripted press never reaches it. So with test input
whose first press comes after the first half of a --secs run, the same long
pass runs also when the final run did not freeze, over the LATE switches and
INPUT; a run counts there when it opens clearly more files than the final run
(it got to a later part of the title), with the same checks as above.

The candidates are
the documented switches that each fix a class of titles; nothing here names a
game. A switch already on in recomp.env is not tried again, nor one the exe
does not read (built from a runtime older than the switch). When
game/default.xbe (--xbe) uses the stock D3D library, RECOMP_D3D_DEVICE with
the title's own device pointer (tools.d3d_wait) is tried first.
"""

from __future__ import annotations

import argparse
import datetime
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import time


def read_log(path):
    """Text of a run's log or of recomp.env. The probe writes each log itself
    from the exe's output, and the runtime reads recomp.env as plain UTF-8,
    so UTF-8 (a leading BOM skipped) is all either needs."""
    with open(path, encoding="utf-8-sig", errors="replace") as fh:
        return fh.read()


# Documented boot fixers (docs/runtime/environment-variables.md), GPU first:
# PGRAPH_TRAP and VBLANK usually only matter once the pushbuffer executes.
CANDIDATES = [
    "RECOMP_PB_EXEC=1",
    "RECOMP_VBLANK=1",
    # The 60 Hz schedule rather than the ~50 Hz tick: a movie or its sound
    # can need the console's rate.
    "RECOMP_VBLANK=paced",
    "RECOMP_PGRAPH_TRAP=1",
    # With RECOMP_PB_EXEC and RECOMP_D3D_DEVICE (tried first, below): D3D's
    # GPU-read word is filled once the executor has run everything submitted.
    "RECOMP_D3D_CAUGHT_UP_FILL=1",
    "RECOMP_AC97_READY=1",
    "RECOMP_ETH_LINK=0",
    "RECOMP_DVD_STRUCTURE=1",
    "RECOMP_USB=1",
    "RECOMP_TITLE_KEVENTS=1",
    "RECOMP_DISPATCH_GATE=1",
    "RECOMP_GUEST_LOCK=1",
    # The console had one CPU: threads that race on a many-core host.
    "RECOMP_GUEST_CPUS=one",
    "RECOMP_CS_MODE=single",
    "RECOMP_CS_MODE=guest",
    "RECOMP_HEAP_RECLAIM=1",
    "RECOMP_EXT_VMA=1",
    "RECOMP_CONTIG_AVOID_IMAGE=1",
    "RECOMP_WIN_PLACEHOLDER=1",
    "RECOMP_CPUID_NO_SIMD=1",
    "RECOMP_FLIP_PACING=1",
    "RECOMP_APU_SSL_ADVANCE=1",
    "RECOMP_ASYNC_IO=1",
    "RECOMP_IO_APC_DEFER=1",
    "RECOMP_SKIP_MOVIES=1",
    # Bundles, tried as one candidate: GPU switches that each show nothing
    # alone on some titles (no frames until the pushbuffer runs AND vblank or
    # the one-CPU gate delivers its interrupt), so one at a time never keeps them.
    "RECOMP_PB_EXEC=1+RECOMP_VBLANK=1",
    "RECOMP_PB_EXEC=1+RECOMP_DISPATCH_GATE=1",
    # One guest thread at a time AND on one core, as on the console: either
    # alone still lets the threads interleave as the console never did.
    "RECOMP_GUEST_LOCK=1+RECOMP_GUEST_CPUS=one",
    "RECOMP_PB_EXEC=1+RECOMP_VBLANK=1+RECOMP_PGRAPH_TRAP=1+RECOMP_DISPATCH_GATE=1",
    # D3D waits on an event its GPU interrupt sets: at startup (vblank), and
    # when the GPU is far behind (a "signal me" software method it patches into
    # the pushbuffer). The wait only blocks with TITLE_KEVENTS, only ends with
    # VBLANK and PGRAPH_TRAP raising the interrupt, and the far-behind test
    # reads the kick latch that only the dma walk writes: each alone shows
    # nothing or hangs. Seen on a loading screen that never ended; with the
    # read-callback fix the title reached its main menu.
    "RECOMP_PB_WALK=dma+RECOMP_TITLE_KEVENTS=1+RECOMP_PGRAPH_TRAP=1+RECOMP_VBLANK=1",
    "RECOMP_PB_WALK=dma+RECOMP_TITLE_KEVENTS=1+RECOMP_PGRAPH_TRAP=1+RECOMP_VBLANK=1"
    "+RECOMP_IO_APC_DEFER=1",
]

# Switches that clear a stall a title hits only after drawing for a while,
# so a --secs run ends before it and shows no gain: D3D's GPU-read word left
# behind once the executor has caught up, two loader threads racing on a
# many-core host, a movie or its sound out of step with the vblank. Tried
# again, in runs as long as the final one, when that run's frames stop
# (late_pass). Seen on a title whose frames stopped about 95 s in, as its
# front-end movie opened: the caught-up fill cleared it.
LATE = [
    "RECOMP_D3D_CAUGHT_UP_FILL=1",
    "RECOMP_GUEST_LOCK=1",
    "RECOMP_GUEST_CPUS=one",
    "RECOMP_VBLANK=paced",
]

# Switches that matter only once a title gets input. Its pad is a USB device
# behind the USB model, so without RECOMP_USB a press from test input never
# reaches it. Tried in the long pass when test input comes late (late_input).
INPUT = [
    "RECOMP_USB=1",
]

# Files come before flips: a loading or black screen can flip thousands of
# times a second, so a switch that lets the title open five times the files at
# a few percent fewer flips got further, not less far.
METRICS = ("alive", "files", "lit", "flips", "threads")


def d3d_candidates(xbe):
    """RECOMP_D3D_DEVICE, both ways, when tools.d3d_wait finds the title's
    D3D device pointer: every title on the stock D3D library stalls at its
    first GPU wait without it, and the address differs per title."""
    if not os.path.isfile(xbe):
        return []
    try:
        from tools.d3d_wait import find_offsets_in_xbe, switch_value
        found, offs = find_offsets_in_xbe(xbe)
    except Exception as e:   # no capstone, or not an XBE
        print("tools.d3d_wait could not read %s (%s): skipping RECOMP_D3D_DEVICE" % (xbe, e))
        return []
    if not found:
        return []
    dev = "RECOMP_D3D_DEVICE=" + switch_value(found[0][0], offs)
    print("%s: D3D device pointer found (tools.d3d_wait), tried first" % xbe)
    # Past its GPU wait a title goes on to create its DirectSound object, which
    # needs the APU: without RECOMP_AC97_READY the stock DSOUND library is left
    # with a half-built object and crashes releasing it (seen on two titles in
    # a row, same registers). So the GPU switches are also tried with it.
    return [dev, "RECOMP_PB_EXEC=1+" + dev,
            "RECOMP_PB_EXEC=1+%s+RECOMP_AC97_READY=1" % dev,
            "RECOMP_PB_EXEC=1+%s+RECOMP_D3D_CAUGHT_UP=1" % dev]


def not_in_exe(exe, tries):
    """The candidates naming a switch the exe never reads. Every switch is a
    getenv("RECOMP_...") string in the runtime linked into the exe, so an exe
    built from an older runtime simply lacks the newer names: trying those
    only costs a run each. An exe with no RECOMP_ string at all (a launcher,
    a script) is not judged."""
    try:
        with open(exe, "rb") as f:
            data = f.read()
    except OSError:
        return []
    if b"RECOMP_" not in data:
        return []
    return [c for c in tries if any(k.encode() not in data for k, _ in pairs(c))]


def pairs(item):
    """[(KEY, VALUE)] of one candidate: KEY=VALUE, or several joined by '+'."""
    return [tuple(p.split("=", 1)) for p in item.split("+")]


def switches(items):
    """{KEY: VALUE} for a list of candidates; later ones win."""
    return dict(kv for item in items for kv in pairs(item))


def supersede(kept):
    """(kept, replaced): `kept` without the picks whose every switch a later
    pick sets to another value, and those picks. After RECOMP_VBLANK=1, a
    later RECOMP_VBLANK=paced is the one that counts, so only it is kept,
    listed and checked. A later pick with the same value (a bundle that
    includes it) replaces nothing. switches() of the kept list is unchanged."""
    out, gone = [], []
    for i, item in enumerate(kept):
        later = switches(kept[i + 1:])
        overridden = all(k in later and later[k] != v for k, v in pairs(item))
        (gone if overridden else out).append(item)
    return out, gone

_FILE_OK = re.compile(r"\[FILE\] (.+?) \(disp \d+ opts .*?-> 0x00000000\s*$", re.M)
_THREAD = re.compile(r"PsCreateSystemThreadEx #(\d+)")
_FLIPS = re.compile(r"\[GPU\] [\d.]+ fps \((\d+) flips\)")
_EXIT = re.compile(r"\[EXIT\] (.+?)\s*$|\*\*\* (KeBugCheck(?:Ex)?: code=0x[0-9A-Fa-f]+)", re.M)
_ACTIVE = re.compile(r"^\s*([A-Za-z0-9_]+)\s*=\s*(\S.*?)\s*$")


def bmp_lit(path, step=8):
    """Percent of the picture that is not black (every step-th pixel), from
    an uncompressed 24/32-bit BMP; 0 when there is no picture. A title screen
    and a black screen can show the same file and frame counts (one title
    opened the same files either way, and drew its title only with
    RECOMP_HEAP_RECLAIM)."""
    try:
        with open(path, "rb") as f:
            d = f.read()
        off, w, h, bpp = (struct.unpack_from("<I", d, 10)[0], struct.unpack_from("<i", d, 18)[0],
                          abs(struct.unpack_from("<i", d, 22)[0]), struct.unpack_from("<H", d, 28)[0])
    except (OSError, TypeError, struct.error):
        return 0
    if bpp not in (24, 32) or w <= 0 or h <= 0:
        return 0
    bpx, row = bpp // 8, (w * (bpp // 8) + 3) & ~3
    seen = lit = 0
    for y in range(0, h, step):
        for x in range(0, w, step):
            i = off + y * row + x * bpx
            if i + 3 > len(d):
                continue
            seen += 1
            lit += d[i] > 16 or d[i + 1] > 16 or d[i + 2] > 16
    return 100 * lit // seen if seen else 0


def measure(log_text, alive, crashed):
    """Progress numbers for one run's log."""
    flips = [int(n) for n in _FLIPS.findall(log_text)]
    return {
        "alive": int(alive),
        "flips": max(flips, default=0),
        "files": len(set(_FILE_OK.findall(log_text))),
        "threads": max((int(n) for n in _THREAD.findall(log_text)), default=0),
        # a bug check is the title giving up, even when the process lives on
        "crashed": crashed or "[CRASH]" in log_text or "KeBugCheck" in log_text,
        # the title's own exit, reboot or bug check ([EXIT] HalReturnToFirmware ...)
        "exit": "".join((_EXIT.findall(log_text) or [("", "")])[-1]),
        # frames were drawn, then none between the last two [GPU] reports
        # (10 s apart): the title froze, though the process lives on
        "stalled": len(flips) >= 2 and flips[-1] == flips[-2] > MIN_ABS["flips"],
        # frames drawn over the last three reports (30 s): still drawing at
        # the end of the run, whatever the total
        "late_flips": flips[-1] - flips[max(len(flips) - 4, 0)] if flips else 0,
    }


MIN_GAIN = 0.10   # of the larger of the two values compared
MIN_ABS = {"flips": 2, "lit": 5}   # a gain must exceed this too: 0 -> 1 flip is 100%, and luck


def further(new, best, noise):
    """True when `new` got further than `best` by more than run-to-run noise.

    Metrics are compared in METRICS order; the first one that differs by more
    than its noise, and by more than MIN_GAIN of the larger value, decides.
    A run that did not crash beats one that did, whatever the numbers.
    """
    if new["crashed"] != best["crashed"]:
        return best["crashed"]   # not crashing beats any score that did
    if best["flips"] > MIN_ABS["flips"] and new["flips"] <= MIN_ABS["flips"]:
        return False   # more files, but drawing stopped: a regression
    for key in METRICS:
        n, b = new.get(key, 0), best.get(key, 0)
        gain = n - b
        floor = max(noise.get(key, 0), MIN_GAIN * max(n, b), MIN_ABS.get(key, 0))
        if abs(gain) > floor:
            return gain > 0
    return False


def behind(new, old, noise, keys=("files", "threads")):
    """The metrics of `keys` on which `new` fell clearly short of `old`: by
    more than run-to-run noise, MIN_GAIN of the larger value and MIN_ABS."""
    out = []
    for key in keys:
        n, o = new.get(key, 0), old.get(key, 0)
        if o - n > max(noise.get(key, 0), MIN_GAIN * max(n, o), MIN_ABS.get(key, 0)):
            out.append(key)
    return out


def long_run_ok(new, base, noise):
    """The checks every long-pass run must pass against `base`: no crash
    where `base` had none, a last frame that is not black, and no clearly
    fewer files or threads. A title that draws a black screen fast, as one did
    with a switch that broke its loading (14 files against 49, 357,724 flips),
    is not past anything. How long a run lived is not compared: a frozen run
    can end on its own early (one at 103 s of 330), and that ranked a broken
    run above it."""
    if new.get("crashed") and not base.get("crashed"):
        return False
    if new.get("lit", 0) <= MIN_ABS["lit"]:
        return False
    return not behind(new, base, noise)


def unfroze(new, froze, noise):
    """True when `new` still drew frames late in the run where `froze`
    stopped drawing, and passes long_run_ok against it. The flip total is not
    the test: a title often flips fast on a loading screen before it freezes,
    so the run that froze can have more flips than one that draws on to the
    end at the game's own rate (one had 36,074 frozen against 29,929
    un-frozen)."""
    if not froze.get("stalled", False) or new.get("stalled", False):
        return False
    if new.get("late_flips", 0) <= MIN_ABS["flips"]:
        return False
    return long_run_ok(new, froze, noise)


def got_further(new, base, noise):
    """True when `new`, in a run as long as `base`, opened clearly more files
    (reached a later part of the title: past its title screen, into a race or
    level), did not freeze, and passes long_run_ok against `base`."""
    if new.get("stalled", False):
        return False
    return long_run_ok(new, base, noise) and bool(behind(base, new, noise, ("files",)))


_PAD_AT = re.compile(r"(?:^|[,\s])(\d+)\s*:")


def late_input(env, secs):
    """The test input the runs inherit, when its first press comes after the
    first half of a `secs` run (or when it can come at any time): its name and
    the second of its first press (None: any time). None when there is none,
    or it comes early enough for the --secs runs to see it.
    RECOMP_PAD_SCRIPT times count from the title's first pad read, so the
    press comes at least that late; RECOMP_PAD_LIVE presses come whenever its
    file is written."""
    if env.get("RECOMP_PAD_LIVE"):
        return "RECOMP_PAD_LIVE", None
    spec = env.get("RECOMP_PAD_SCRIPT", "")
    if not spec:
        return None
    if spec.startswith("@"):
        try:
            spec = read_log(spec[1:])
        except OSError:
            return "RECOMP_PAD_SCRIPT", None   # the runtime cannot read it either
    times = [int(t) for t in _PAD_AT.findall(spec)]
    if not times:
        return None
    first = min(times) / 1000.0
    return ("RECOMP_PAD_SCRIPT", first) if first >= secs / 2 else None


def crashed_further(new, best, noise):
    """True when `new` crashed but only after getting past where `best` stops:
    more files, threads or flips than the best run, crash or no crash."""
    if not new["crashed"] or best["crashed"]:
        return False
    return further(dict(new, crashed=False, alive=best["alive"]), best, noise)


_END = (b"[EXIT]", b"KeBugCheck")   # the title is done, though the process lives on


def run_once(cmd, extra_env, secs, log_path, cwd=None):
    """Run the game up to `secs`; stop it at its first [EXIT] or bug check line,
    so `alive` is when the title gave up, not when the process got round to
    closing."""
    env = dict(os.environ)
    env.update(extra_env)
    # A picture says what a frame count cannot (title screen or splash), so
    # every run leaves its last frame beside its log (with RECOMP_PB_EXEC).
    shot = os.path.abspath(log_path[:-4] if log_path.endswith(".log") else log_path) + "_frame"
    env.setdefault("RECOMP_FB_DUMP", shot)
    start = time.monotonic()
    code, seen = None, b""
    with open(log_path, "wb") as log, open(log_path, "rb") as tail:
        proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT,
                                env=env, cwd=cwd)
        while time.monotonic() - start < secs:
            code = proc.poll()
            seen = seen[-16:] + tail.read()
            if code is not None or any(m in seen for m in _END):
                break
            time.sleep(0.1)
        alive = time.monotonic() - start
        if code is None:
            proc.kill()
            proc.wait()
    crashed = code not in (None, 0)
    m = measure(read_log(log_path), min(alive, secs), crashed)
    frames = sorted(glob.glob(glob.escape(shot) + "*.bmp"))
    for f in frames[:-1]:
        os.remove(f)          # one picture per run is plenty
    m["shot"] = frames[-1] if frames else None
    m["lit"] = bmp_lit(m["shot"])
    m["log"] = os.path.basename(log_path)
    return m


def active_switches(env_path):
    """{KEY: VALUE} already on in recomp.env."""
    out = {}
    if env_path and os.path.exists(env_path):
        for line in read_log(env_path).splitlines():
            m = _ACTIVE.match(line)
            if m and not line.lstrip().startswith("#"):
                out[m.group(1)] = m.group(2)
    return out


def lock(env_path, kept, notes):
    """Turn kept switches on in recomp.env: uncomment its line, or append."""
    text = read_log(env_path) if os.path.exists(env_path) else ""
    lines = text.splitlines()
    stamp = datetime.date.today().isoformat()
    for key, value in switches(kept).items():
        item = next(i for i in kept if (key, value) in pairs(i))
        note = "# env_probe %s: %s" % (stamp, notes[item])
        pat = re.compile(r"^\s*#\s*%s\s*=" % re.escape(key))
        for i, line in enumerate(lines):
            if pat.match(line):
                lines[i:i + 1] = [note, "%s=%s" % (key, value)]
                break
        else:
            lines += [note, "%s=%s" % (key, value)]
    with open(env_path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(lines) + "\n")


def _fmt(m):
    s = " ".join("%s %d" % (k, m[k]) for k in METRICS)
    s += " CRASH" if m["crashed"] else ""
    s += " FROZE" if m.get("stalled") else ""
    return s + (" (exit: %s)" % m["exit"] if m["exit"] else "")


def late_pass(cmd, kept, final, noise, tries, secs, logs, test_input=None):
    """The LATE switches not on yet, tried on top of `kept` in `secs`-long
    runs, when the final run (`final`) froze; with `test_input` (late_input()),
    also when it did not, and the INPUT switches too. Returns (picks, the run
    with exactly kept + picks, or None)."""
    pool = LATE + (INPUT if test_input else [])
    late = [c for c in pool if c in tries and switches(kept + [c]) != switches(kept)]
    if not late or final["crashed"]:
        return [], None
    if final.get("stalled"):
        helped = unfroze
        print("\nThe final run's frames stopped. The switches for a stall that comes"
              " late, %gs each, on top of the picks:" % secs)
    elif test_input:
        helped = got_further
        name, at = test_input
        print("\n%s presses %s, late for the short runs. The switches that"
              " matter once a title has input or has drawn a while, %gs each,"
              " on top of the picks (kept when a run opens clearly more files):"
              % (name, "from %gs" % at if at is not None else "at any time", secs))
    else:
        return [], None
    verdict_ok = "frames go on" if helped is unfroze else "got further"

    def run(items, name):
        return run_once(cmd, switches(kept + items), secs,
                        os.path.join(logs, "late_%s.log" % re.sub(r"\W", "_", name)))

    together = run(late, "together")
    ok = helped(together, final, noise)
    print("%-28s %s   %s" % ("all %d together" % len(late), _fmt(together),
                             verdict_ok if ok else "no help"))
    def prune(picks, base):
        # Each left out once: the ones the title does as well without are
        # dropped. `match` is the run of exactly the picks left.
        match = base
        for item in list(picks) if len(picks) > 1 else []:
            rest = [c for c in picks if c != item]
            m = run(rest, "without_" + item)
            if helped(m, final, noise) and not behind(m, match, noise):
                picks, match = rest, m
                verdict = "DROP (%s without it)" % verdict_ok
            else:
                verdict = "needed"
            print("without %-20s %s   %s" % (item, _fmt(m), verdict))
        return picks, match

    if ok:
        return prune(list(late), together)
    # Together they did not help (or crashed): one of them may be what
    # breaks the rest, so each left out of the whole set once, then (with
    # the first set whose frames go on) the rest pruned as above. A pair that
    # only helps together is still found when a third switch breaks it.
    for item in late if len(late) > 2 else []:
        rest = [c for c in late if c != item]
        m = run(rest, "all_but_" + item)
        ok = helped(m, final, noise)
        print("all but %-20s %s   %s" % (item, _fmt(m), verdict_ok if ok else "no help"))
        if ok:
            return prune(rest, m)
    # Not even that: one at a time.
    for item in late:
        m = run([item], item)
        ok = helped(m, final, noise)
        print("%-28s %s   %s" % (item, _fmt(m), "KEEP (%s)" % verdict_ok if ok else "no help"))
        if ok:
            return [item], m
    return [], None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("cmd", nargs="+", help="the game's exe (and any arguments)")
    ap.add_argument("--secs", type=float, default=30, help="seconds per run (30)")
    ap.add_argument("--env", default="recomp.env",
                    help="the game's recomp.env, read and (with --lock) written")
    ap.add_argument("--only", default="",
                    help="comma-separated KEY=VALUE list to try instead of the defaults;"
                         " A=1+B=1 tries two switches as one candidate")
    ap.add_argument("--logs", default="env_probe", help="folder for each run's log")
    ap.add_argument("--lock", action="store_true",
                    help="write the switches that helped into --env")
    ap.add_argument("--passes", type=int, default=2,
                    help="passes over the switches; a pass after the first only"
                         " retries those tried before the last KEEP (2)")
    ap.add_argument("--branches", type=int, default=1,
                    help="candidates that crash after getting further, each"
                         " tried with the others on top (1; 0 = off)")
    ap.add_argument("--final-secs", type=float, default=150,
                    help="one last run with every kept switch, this long, for the"
                         " picture: many titles reach their menu after --secs; when"
                         " its frames stop, the LATE switches get runs this long"
                         " (150; 0 = off)")
    ap.add_argument("--xbe", default=os.path.join("game", "default.xbe"),
                    help="the title's XBE, read for its D3D device pointer"
                         " (game/default.xbe)")
    args = ap.parse_args(argv)

    on = active_switches(args.env)
    tries = ([c.strip() for c in args.only.split(",") if c.strip()]
             or d3d_candidates(args.xbe) + CANDIDATES)
    for c in tries:
        if not all("=" in p for p in c.split("+")):
            print("skipped %r: want KEY=VALUE (or KEY=VALUE+KEY=VALUE)" % c)
    tries = [c for c in tries
             if all("=" in p for p in c.split("+"))
             and not all(k in on for k, _ in pairs(c))]
    if not args.only:
        missing = not_in_exe(args.cmd[0], tries)
        if missing:
            print("skipped %d switch(es) %s does not read (built from an older"
                  " runtime?): %s" % (len(missing), args.cmd[0], ", ".join(missing)))
            tries = [c for c in tries if c not in missing]
    os.makedirs(args.logs, exist_ok=True)
    print("recomp.env: %s (%d switch(es) already on)" % (args.env, len(on)))
    test_input = late_input(os.environ, args.secs) if args.final_secs > args.secs else None
    if test_input:
        name, at = test_input
        print("%s: the first press comes %s, late for %gs runs; switches that need"
              " input are tried again in the %gs runs at the end"
              % (name, "at %gs or later" % at if at is not None else "at any time",
                 args.secs, args.final_secs))
    print("%d candidate(s), %gs each, plus 2 plain runs and a check of the picks:"
          " about %d min" % (len(tries), args.secs, (len(tries) + 5) * args.secs // 60 + 1))

    plain = [run_once(args.cmd, {}, args.secs, os.path.join(args.logs, "plain%d.log" % i))
             for i in (1, 2)]
    noise = {k: abs(plain[0][k] - plain[1][k]) for k in METRICS}
    best = max(plain, key=lambda m: tuple(m[k] for k in METRICS))
    print("plain run:     %s   (run-to-run noise: %s)"
          % (_fmt(best), ", ".join("%s %d" % (k, noise[k]) for k in METRICS)))

    if best["alive"] < 1:
        print("NOTE: the game ends within a second (%s). Look at %s first: a switch"
              " can only help if the title gets past that point."
              % (best["exit"] or "no [EXIT] line; see the log",
                 os.path.join(args.logs, "plain1.log")))
    print("(each switch is tried on top of the ones kept above it)")
    kept, notes, branches, replaced = [], {}, [], []
    todo, run_no = list(tries), 0
    for pass_no in range(1, max(args.passes, 1) + 1):
        last_keep = -1
        if pass_no > 1:
            print("\nPass %d: the switches tried before the last KEEP, again on top of: %s"
                  % (pass_no, ", ".join(kept)))
        for idx, item in enumerate(todo):
            extra = switches(kept + [item])
            if extra == switches(kept):
                continue   # a bundle of switches already kept
            run_no += 1
            log = os.path.join(args.logs, "%02d_%s.log" % (run_no, re.sub(r"\W", "_", item)))
            m = run_once(args.cmd, extra, args.secs, log)
            if further(m, best, noise):
                gains = ", ".join("%s %+d" % (k, m[k] - best[k]) for k in METRICS
                                  if m[k] != best[k])
                notes[item] = gains
                kept, gone = supersede(kept + [item])
                replaced += gone
                best = m
                last_keep = idx
                verdict = "KEEP (%s)" % gains
            elif crashed_further(m, best, noise):
                if item not in branches:
                    branches.append(item)
                verdict = "crashed further on (tried with the others below)"
            elif m["crashed"] and not best["crashed"]:
                verdict = "crashed"
            else:
                verdict = "no gain"
            print("%-28s %s   %s" % (item, _fmt(m), verdict))
        # A switch that did nothing before a later KEEP may help on top of it:
        # the GPU switches show nothing while the title still fails its media
        # check, so the ones tried before the last KEEP get one more go.
        todo = [c for c in todo[:max(last_keep, 0)] if c not in kept + replaced]
        if not todo:
            break

    for base in branches[:max(args.branches, 0)]:
        if all(k in switches(kept) for k, _ in pairs(base)):
            continue   # kept since, on top of something else
        print("\nOn top of %s (it crashed after getting further):" % base)
        for item in tries:
            if item == base or item in kept or len(pairs(item)) > 1:
                continue   # bundles were tried; the singles cover them here
            extra = switches(kept + [base, item])
            if extra == switches(kept + [base]):
                continue
            log = os.path.join(args.logs, "branch_%s__%s.log"
                               % (re.sub(r"\W", "_", base), re.sub(r"\W", "_", item)))
            m = run_once(args.cmd, extra, args.secs, log)
            if not m["crashed"] and further(m, best, noise):
                gains = ", ".join("%s %+d" % (k, m[k] - best[k]) for k in METRICS
                                  if m[k] != best[k])
                notes[base] = "with %s: %s" % (item, gains)
                notes[item] = "with %s: %s" % (base, gains)
                kept, gone = supersede(kept + [base, item])
                replaced += gone
                best = m
                print("  + %-24s %s   KEEP both (%s)" % (item, _fmt(m), gains))
                break
            print("  + %-24s %s   %s" % (item, _fmt(m),
                                         "crashed" if m["crashed"] else "no gain"))

    if len(kept) > 1:
        print("\nCheck: each kept switch left out once")
        for item in list(kept):
            rest = [c for c in kept if c != item]
            log = os.path.join(args.logs, "check_without_%s.log" % re.sub(r"\W", "_", item))
            m = run_once(args.cmd, switches(rest), args.secs, log)
            if further(best, m, noise):
                verdict = "needed"
            else:
                kept.remove(item)
                verdict = "DROP (no worse without it)"
            print("without %-20s %s   %s" % (item, _fmt(m), verdict))

    print()
    if kept:
        print("Helped: %s" % ", ".join(kept))
    else:
        print("No new switch got the game further in %gs runs." % args.secs)
    # The final run comes also when nothing new was kept: a later run has
    # the earlier picks on in recomp.env already, and its picture
    # still says how far the title gets with them.
    if args.final_secs > args.secs:
        # The picks are judged in --secs runs, but a title often shows its menu
        # only after its intro (one reached it at 45 s with 30 s runs, so the
        # saved frame was a blank loading screen). One longer run with them all
        # gives the picture that says how far the title really gets. 150 s,
        # not 90: one title froze about 95 s in, which a 90 s run never saw.
        m = run_once(args.cmd, switches(kept), args.final_secs,
                     os.path.join(args.logs, "final.log"))
        print("final run, %gs: %s" % (args.final_secs, _fmt(m)))
        if m.get("shot"):
            best = m
        picks, late = late_pass(args.cmd, kept, m, noise, tries, args.final_secs,
                                args.logs, test_input)
        if picks:
            gains = ", ".join("%s %+d" % (k, late[k] - m[k]) for k in METRICS
                              if late[k] != m[k])
            why = ("frames go on past a late stall" if m.get("stalled")
                   else "further with late test input")
            for item in picks:
                notes[item] = "%s (%s)" % (why, gains)
            # A late pick can set a switch already kept to another value
            # (RECOMP_VBLANK=paced after =1): the later one replaces it.
            kept, gone = supersede(kept + picks)
            print("Helped past the stall: %s%s" % (
                ", ".join(picks), " (replaces %s)" % ", ".join(gone) if gone else ""))
            print("Kept: %s" % ", ".join(kept))
            print("The kept set's own run: %s, %s" % (late.get("log", "?"), _fmt(late)))
            if late.get("shot"):
                best = late
        elif m.get("stalled"):
            print("The final run's frames stopped and no switch here got past it:"
                  " look at the end of %s." % os.path.join(args.logs, "final.log"))
    if best.get("shot"):
        pic = os.path.join(args.logs, "best_frame.bmp")
        shutil.copyfile(best["shot"], pic)
        print("Last frame of the best run: %s (is it the title screen?)" % pic)
    if not kept:
        print("No switch got the game further. recomp.env unchanged.")
        return 0
    if args.lock:
        lock(args.env, kept, notes)
        print("Locked into %s." % args.env)
    else:
        print("Run again with --lock to write them into %s." % args.env)
    return 0


if __name__ == "__main__":
    sys.exit(main())
