"""Check this PC has everything xboxrecomp needs, and say how to fix what's missing.

Run it first, before any recompilation work. Every line is PASS, WARN or FAIL.
FAIL means a step of Getting Started will not work until it is fixed. WARN
means something optional is missing, or will slow you down. Each problem
line is followed by a "Fix:" line in plain words.

    py -3 -m tools.setup_check                       # Windows
    python3 -m tools.setup_check                     # Linux / macOS
    py -3 -m tools.setup_check --xbe "D:\\Games\\MyGame\\default.xbe"

The same text is written to setup_check.log in the current folder (change it
with --log, turn it off with --log ""), so you can paste it when asking for
help. Exit code is 1 if anything FAILed, else 0.

Checks only: it never installs or changes anything.
"""

from __future__ import annotations

import argparse
import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent   # the xboxrecomp checkout

PASS, WARN, FAIL = "PASS", "WARN", "FAIL"
MIN_PYTHON = (3, 10)
MIN_CMAKE = (3, 20)
MIN_VS = 17          # Visual Studio 2022
MIN_FREE_GB = 10     # ponytail: rough guess; gen/*.c plus build objects for one title


class Check:
    def __init__(self, status, name, detail, fix=""):
        self.status, self.name, self.detail, self.fix = status, name, detail, fix


def parse_version(text):
    """First dotted number in text, as a tuple of ints ('cmake version 3.28.1' -> (3, 28, 1))."""
    m = re.search(r"(\d+)\.(\d+)(?:\.(\d+))?", text or "")
    return tuple(int(g) for g in m.groups() if g is not None) if m else None


def _run(cmd):
    """stdout+stderr of cmd, or None if it can't run."""
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=30)
    except (OSError, subprocess.SubprocessError):
        return None
    return (p.stdout or "") + (p.stderr or "")


def _py():
    return "py -3" if os.name == "nt" else "python3"


# --- individual checks ------------------------------------------------------

def check_os(system):
    machine = platform.machine()
    if system in ("Windows", "Linux", "Darwin"):
        note = "" if system == "Windows" else " (OpenGL back end; Windows is the most complete)"
        return Check(PASS, "Operating system", f"{system} {platform.release()} {machine}{note}")
    return Check(WARN, "Operating system", f"{system} is untested",
                 "Use Windows 10/11, Linux or macOS.")


def check_python(version=None):
    v = tuple(version or sys.version_info[:3])
    text = ".".join(map(str, v))
    if v[:2] >= MIN_PYTHON:
        return Check(PASS, "Python", f"{text} at {sys.executable}")
    return Check(FAIL, "Python", f"{text} is too old (need 3.10 or newer)",
                 "Install Python 3.12 from python.org, then open a new terminal.")


def check_py_launcher(system, which=shutil.which):
    if system != "Windows":
        return None
    if which("py"):
        return Check(PASS, "Python launcher (py)", "found")
    return Check(WARN, "Python launcher (py)", "not found; the docs use 'py -3'",
                 "Reinstall Python from python.org with 'py launcher' ticked, "
                 "or type 'python' where the docs say 'py -3'.")


def check_module(name, required, why):
    try:
        mod = __import__(name)
    except ImportError:
        return Check(FAIL if required else WARN, f"Python package: {name}",
                     f"not installed ({why})",
                     f"Run: {_py()} -m pip install {name}  "
                     "(plain 'pip' can install into a different Python).")
    ver = getattr(mod, "__version__", "") or ""
    return Check(PASS, f"Python package: {name}", f"{ver} ({why})".strip())


def check_git(which=shutil.which):
    if not which("git"):
        return Check(FAIL, "Git", "not found",
                     "Install Git from git-scm.com (Windows: 'Git for Windows'), "
                     "then open a new terminal.")
    return Check(PASS, "Git", (_run(["git", "--version"]) or "").strip())


def check_cmake(which=shutil.which, run=_run):
    if not which("cmake"):
        return Check(FAIL, "CMake", "not found",
                     "Install CMake 3.20+ from cmake.org (tick 'add to PATH'). "
                     "Visual Studio's copy only works inside its Developer prompt.")
    v = parse_version(run(["cmake", "--version"]))
    if not v or v[:2] < MIN_CMAKE:
        return Check(FAIL, "CMake", f"version {v} is too old (need 3.20+)",
                     "Install a newer CMake from cmake.org.")
    return Check(PASS, "CMake", ".".join(map(str, v)))


def _vswhere():
    base = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    p = Path(base) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    return str(p) if p.exists() else None


def check_compiler(system, which=shutil.which, run=_run, vswhere=_vswhere):
    if system == "Windows":
        vw = vswhere()
        out = run([vw, "-latest", "-products", "*", "-requires",
                   "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                   "-property", "installationVersion"]) if vw else None
        v = parse_version(out)
        if not v:
            return Check(FAIL, "C compiler (Visual Studio)",
                         "no Visual Studio with the C++ tools found",
                         "Install Visual Studio 2022 Community, and tick "
                         "'Desktop development with C++' in the installer.")
        if v[0] < MIN_VS:
            return Check(FAIL, "C compiler (Visual Studio)",
                         f"version {v[0]} found, need 2022 (17) or newer",
                         "Install Visual Studio 2022 Community with "
                         "'Desktop development with C++'.")
        return Check(PASS, "C compiler (Visual Studio)", f"{'.'.join(map(str, v))} with C++ tools")
    for cc in ("clang", "gcc", "cc"):
        if which(cc):
            return Check(PASS, "C compiler", (run([cc, "--version"]) or cc).splitlines()[0])
    fix = ("Run: xcode-select --install" if system == "Darwin"
           else "Run: bash tools/linux/install_deps.sh")
    return Check(FAIL, "C compiler", "no clang or gcc found", fix)


def check_test_compiler(system, which=shutil.which):
    """The unit tests that compile lifted C look for a compiler on PATH and SKIP without one."""
    found = [c for c in ("clang", "cl", "gcc") if which(c)]
    if found:
        return Check(PASS, "Compiler on PATH (for tests)", ", ".join(found))
    fix = ("Open 'x64 Native Tools Command Prompt for VS 2022', or add LLVM: "
           r"C:\Program Files\LLVM\bin to PATH." if system == "Windows"
           else "Install clang or gcc.")
    return Check(WARN, "Compiler on PATH (for tests)",
                 "none; the lifter tests will SKIP instead of run", fix)


def check_posix_libs(system, which=shutil.which, run=_run):
    if system not in ("Linux", "Darwin"):
        return []
    fix = ("Run: brew install sdl2 libepoxy pkg-config" if system == "Darwin"
           else "Run: bash tools/linux/install_deps.sh")
    if not which("pkg-config"):
        return [Check(WARN, "SDL2 / libepoxy", "pkg-config not found, can't check", fix)]
    out = []
    for pkg in ("sdl2", "epoxy"):
        v = (run(["pkg-config", "--modversion", pkg]) or "").strip()
        if parse_version(v):
            out.append(Check(PASS, f"Library: {pkg}", v))
        else:
            out.append(Check(FAIL, f"Library: {pkg}", "not found", fix))
    return out


def check_checkout(root=ROOT, run=_run):
    missing = [p for p in ("CMakeLists.txt", "include", "src", "tools", "templates/new-game")
               if not (root / p).exists()]
    if missing:
        return Check(FAIL, "xboxrecomp checkout", f"{root} is missing {', '.join(missing)}",
                     "Clone it again: git clone https://github.com/sp00nznet/xboxrecomp.git")
    rev = (run(["git", "-C", str(root), "log", "-1", "--format=%h %cs"]) or "").strip()
    rev = rev if re.match(r"^[0-9a-f]{7,} ", rev) else "not a git clone"
    return Check(PASS, "xboxrecomp checkout", f"{root} ({rev})")


def check_toolkit_build(root=ROOT):
    if (root / "build" / "CMakeCache.txt").exists():
        return Check(PASS, "Toolkit build folder", str(root / "build"))
    return Check(WARN, "Toolkit build folder", "not configured yet (fine on a fresh clone)",
                 "When you reach Getting Started step 6: "
                 "cmake -S . -B build  then  cmake --build build --config Release")


def check_disk(root=ROOT, usage=shutil.disk_usage):
    free_gb = usage(str(root)).free / 1e9
    if free_gb >= MIN_FREE_GB:
        return Check(PASS, "Free disk space", f"{free_gb:.0f} GB")
    return Check(WARN, "Free disk space", f"only {free_gb:.1f} GB free",
                 f"Free up space. One game's generated C and build can use {MIN_FREE_GB} GB or more.")


def check_xbe(path):
    if not path:
        return None
    p = Path(path)
    if not p.is_file():
        return Check(FAIL, "Game XBE", f"{p} not found",
                     "Check the path. Put it in quotes if it has spaces.")
    with open(p, "rb") as fh:
        magic = fh.read(4)
    if magic != b"XBEH":
        return Check(FAIL, "Game XBE", f"{p} is not an XBE (no XBEH header)",
                     "Use the game's default.xbe, extracted from your own disc.")
    return Check(PASS, "Game XBE", f"{p} ({p.stat().st_size / 1e6:.1f} MB)")


# --- run + report -----------------------------------------------------------

def run_checks(system=None, xbe=None):
    system = system or platform.system()
    checks = [
        check_os(system),
        check_python(),
        check_py_launcher(system),
        check_module("capstone", True, "needed to disassemble the XBE"),
        check_module("pefile", False, "needed by tools.fusion and its tests"),
        check_module("pytest", False, "needed only to run the test suite"),
        check_git(),
        check_cmake(),
        check_compiler(system),
        check_test_compiler(system),
        *check_posix_libs(system),
        check_checkout(),
        check_toolkit_build(),
        check_disk(),
        check_xbe(xbe),
    ]
    return [c for c in checks if c is not None]


def format_report(checks):
    lines = ["xboxrecomp setup check", "=" * 22, ""]
    for c in checks:
        lines.append(f"[{c.status}] {c.name}: {c.detail}")
        if c.fix and c.status != PASS:
            lines.append(f"       Fix: {c.fix}")
    n = {s: sum(c.status == s for c in checks) for s in (PASS, WARN, FAIL)}
    lines += ["", f"Result: {n[PASS]} pass, {n[WARN]} warn, {n[FAIL]} fail"]
    if n[FAIL]:
        lines.append("Fix every FAIL line above, open a new terminal, and run this again.")
    else:
        lines.append("Ready. Next: docs/GETTING_STARTED.md, Step 1.")
    return "\n".join(lines) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--xbe", help="also check this game XBE can be read")
    ap.add_argument("--log", default="setup_check.log",
                    help='write the report here too ("" = don\'t write)')
    args = ap.parse_args(argv)
    checks = run_checks(xbe=args.xbe)
    text = format_report(checks)
    sys.stdout.write(text)
    if args.log:
        Path(args.log).write_text(text, encoding="utf-8")
        print(f"Saved to {Path(args.log).resolve()}")
    return 1 if any(c.status == FAIL for c in checks) else 0


if __name__ == "__main__":
    sys.exit(main())
